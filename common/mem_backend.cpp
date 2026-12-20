#include "mem_backend.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <unistd.h>

namespace kmem {

namespace {

constexpr size_t PAGEMAP_BATCH_PAGES = 4096;
constexpr size_t IOV_BATCH_MAX = 1024;
constexpr uint64_t PM_PRESENT = 1ULL << 63;
constexpr uint64_t PM_SWAPPED = 1ULL << 62;

bool contains_ci(const std::string &hay, const char *needle) {
    if (!needle || !*needle) return false;
    std::string nh(hay.size(), '\0');
    std::string nn;
    for (size_t i = 0; i < hay.size(); ++i) {
        nh[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(hay[i])));
    }
    for (const char *p = needle; *p; ++p) {
        nn.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*p))));
    }
    return nh.find(nn) != std::string::npos;
}

std::string trim_copy(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string read_small_file(const char *path) {
    FILE *f = std::fopen(path, "rb");
    if (!f) return {};
    char buf[512];
    size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    return std::string(buf, n);
}

ssize_t pread_full(int fd, void *buf, size_t len, uint64_t offset) {
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = ::pread64(fd, dst + done, len - done, static_cast<off64_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return done > 0 ? static_cast<ssize_t>(done) : -errno;
        }
        if (n == 0) break;
        done += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(done);
}

ssize_t pwrite_full(int fd, const void *buf, size_t len, uint64_t offset) {
    const uint8_t *src = static_cast<const uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = ::pwrite64(fd, src + done, len - done, static_cast<off64_t>(offset + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return done > 0 ? static_cast<ssize_t>(done) : -errno;
        }
        if (n == 0) break;
        done += static_cast<size_t>(n);
    }
    return static_cast<ssize_t>(done);
}

} // namespace

size_t value_type_size(ValueType t) {
    switch (t) {
        case ValueType::I8:  return 1;
        case ValueType::I16: return 2;
        case ValueType::I32: return 4;
        case ValueType::F32: return 4;
        case ValueType::I64: return 8;
        case ValueType::F64: return 8;
    }
    return 4;
}

const char *value_type_code(ValueType t) {
    switch (t) {
        case ValueType::I8:  return "B";
        case ValueType::I16: return "W";
        case ValueType::I32: return "D";
        case ValueType::F32: return "F";
        case ValueType::I64: return "Q";
        case ValueType::F64: return "E";
    }
    return "D";
}

bool parse_value_type(const std::string &s, ValueType &out) {
    std::string u;
    for (unsigned char c : s) {
        if (!std::isspace(c)) u.push_back(static_cast<char>(std::toupper(c)));
    }
    if (u == "B" || u == "I8" || u == "BYTE") { out = ValueType::I8; return true; }
    if (u == "W" || u == "I16" || u == "WORD" || u == "2BYTES") { out = ValueType::I16; return true; }
    if (u == "D" || u == "I32" || u == "DWORD" || u == "4BYTES") { out = ValueType::I32; return true; }
    if (u == "F" || u == "F32" || u == "FLOAT") { out = ValueType::F32; return true; }
    if (u == "Q" || u == "I64" || u == "QWORD" || u == "8BYTES") { out = ValueType::I64; return true; }
    if (u == "E" || u == "F64" || u == "DOUBLE") { out = ValueType::F64; return true; }
    return false;
}

const char *region_tag_name(uint32_t tag) {
    switch (tag) {
        case REG_A:  return "A";
        case REG_CA: return "Ca";
        case REG_CD: return "Cd";
        case REG_CB: return "Cb";
        case REG_JH: return "Jh";
        case REG_XA: return "Xa";
        case REG_XS: return "Xs";
        default:     return "O";
    }
}

uint32_t parse_region_mask(const std::string &s) {
    if (s.empty() || s == "ALL" || s == "all") return REG_ALL;
    uint32_t mask = 0;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        std::string t = trim_copy(tok);
        for (char &c : t) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (t == "A") mask |= REG_A;
        else if (t == "CA") mask |= REG_CA;
        else if (t == "CD") mask |= REG_CD;
        else if (t == "CB") mask |= REG_CB;
        else if (t == "JH") mask |= REG_JH;
        else if (t == "XA") mask |= REG_XA;
        else if (t == "XS") mask |= REG_XS;
        else if (t == "O" || t == "OTHER") mask |= REG_OTHER;
    }
    return mask ? mask : REG_DEFAULT;
}

bool parse_value_bytes(ValueType t, const std::string &text, uint64_t &raw_out) {
    std::string s = trim_copy(text);
    if (s.empty()) return false;
    errno = 0;
    char *endp = nullptr;
    raw_out = 0;
    switch (t) {
        case ValueType::I8: {
            long long v = std::strtoll(s.c_str(), &endp, 0);
            if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
            int8_t b = static_cast<int8_t>(v);
            std::memcpy(&raw_out, &b, sizeof(b));
            return true;
        }
        case ValueType::I16: {
            long long v = std::strtoll(s.c_str(), &endp, 0);
            if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
            int16_t w = static_cast<int16_t>(v);
            std::memcpy(&raw_out, &w, sizeof(w));
            return true;
        }
        case ValueType::I32: {
            long long v = std::strtoll(s.c_str(), &endp, 0);
            if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
            int32_t d = static_cast<int32_t>(v);
            std::memcpy(&raw_out, &d, sizeof(d));
            return true;
        }
        case ValueType::I64: {
            long long v = std::strtoll(s.c_str(), &endp, 0);
            if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
            int64_t q = static_cast<int64_t>(v);
            std::memcpy(&raw_out, &q, sizeof(q));
            return true;
        }
        case ValueType::F32: {
            float v = std::strtof(s.c_str(), &endp);
            if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
            std::memcpy(&raw_out, &v, sizeof(v));
            return true;
        }
        case ValueType::F64: {
            double v = std::strtod(s.c_str(), &endp);
            if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
            std::memcpy(&raw_out, &v, sizeof(v));
            return true;
        }
    }
    return false;
}

std::string format_value_bytes(ValueType t, uint64_t raw) {
    char buf[64];
    switch (t) {
        case ValueType::I8: {
            int8_t v = 0; std::memcpy(&v, &raw, sizeof(v));
            std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(v));
            return buf;
        }
        case ValueType::I16: {
            int16_t v = 0; std::memcpy(&v, &raw, sizeof(v));
            std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(v));
            return buf;
        }
        case ValueType::I32: {
            int32_t v = 0; std::memcpy(&v, &raw, sizeof(v));
            std::snprintf(buf, sizeof(buf), "%d", v);
            return buf;
        }
        case ValueType::I64: {
            int64_t v = 0; std::memcpy(&v, &raw, sizeof(v));
            std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v));
            return buf;
        }
        case ValueType::F32: {
            float v = 0.0f; std::memcpy(&v, &raw, sizeof(v));
            std::snprintf(buf, sizeof(buf), "%.4g", static_cast<double>(v));
            return buf;
        }
        case ValueType::F64: {
            double v = 0.0; std::memcpy(&v, &raw, sizeof(v));
            std::snprintf(buf, sizeof(buf), "%.8g", v);
            return buf;
        }
    }
    return "0";
}

MemBackend::MemBackend() {
    reopen_driver();
}

MemBackend::~MemBackend() {
    close_mem_fd();
    close_driver();
}

bool MemBackend::reopen_driver() {
    close_driver();
    drv_fd_ = ::open(KMEM_DRV_DEVICE, O_RDWR | O_CLOEXEC);
    return drv_fd_ >= 0;
}

void MemBackend::close_driver() {
    if (drv_fd_ >= 0) {
        ::close(drv_fd_);
        drv_fd_ = -1;
    }
}

DriverInfo MemBackend::driver_info() const {
    DriverInfo out;
    if (drv_fd_ < 0) return out;
    struct kmem_drv_info kinfo{};
    if (::ioctl(drv_fd_, KMEM_IOC_INFO, &kinfo) == 0) {
        out.available = true;
        out.version = kinfo.version;
        out.num_brps = kinfo.num_brps;
        out.num_wrps = kinfo.num_wrps;
        out.has_step_fix = (kinfo.has_step_fix != 0);
        out.active_slots = kinfo.active_slots;
    }
    return out;
}

bool MemBackend::wp_add(int pid, int tid, uint32_t slot, uint32_t bptype, uint32_t bpsize,
                        uint64_t addr, uint32_t *attached_threads, int *err_out) const {
    if (drv_fd_ < 0) {
        if (err_out) *err_out = ENODEV;
        return false;
    }
    struct kmem_wp_add_req req{};
    req.pid = static_cast<__u32>(pid);
    req.tid = static_cast<__s32>(tid);
    req.slot = slot;
    req.bptype = bptype;
    req.bpsize = bpsize;
    req.addr = addr;
    if (::ioctl(drv_fd_, KMEM_IOC_WP_ADD, &req) != 0) {
        if (err_out) *err_out = errno;
        return false;
    }
    if (attached_threads) *attached_threads = req.attached_threads;
    return true;
}

bool MemBackend::wp_del(uint32_t slot) const {
    if (drv_fd_ < 0) return false;
    struct kmem_wp_del_req req{};
    req.slot = slot;
    return ::ioctl(drv_fd_, KMEM_IOC_WP_DEL, &req) == 0;
}

bool MemBackend::wp_clear() const {
    if (drv_fd_ < 0) return false;
    return ::ioctl(drv_fd_, KMEM_IOC_WP_CLEAR) == 0;
}

int MemBackend::wp_poll(uint32_t timeout_ms, std::vector<kmem_wp_event> &events,
                        uint32_t max_events, uint32_t *dropped_out) const {
    events.clear();
    if (drv_fd_ < 0) return -ENODEV;
    if (max_events == 0) return 0;
    if (max_events > 512) max_events = 512;

    events.resize(max_events);
    struct kmem_wp_poll_req req{};
    req.timeout_ms = timeout_ms;
    req.max_events = max_events;
    req.events_ptr = reinterpret_cast<__u64>(events.data());

    if (::ioctl(drv_fd_, KMEM_IOC_WP_POLL, &req) != 0) {
        int e = errno;
        events.clear();
        return -e;
    }
    events.resize(req.count);
    if (dropped_out) *dropped_out = req.dropped;
    return static_cast<int>(req.count);
}

void MemBackend::ensure_mem_fd() const {
    if (mem_fd_ >= 0 || pid_ <= 0) return;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/mem", pid_);
    mem_fd_ = ::open(path, O_RDWR | O_CLOEXEC);
    if (mem_fd_ < 0) {
        mem_fd_ = ::open(path, O_RDONLY | O_CLOEXEC);
    }
}

void MemBackend::close_mem_fd() const {
    if (mem_fd_ >= 0) {
        ::close(mem_fd_);
        mem_fd_ = -1;
    }
}

std::vector<ProcInfo> MemBackend::list_processes(bool user_apps_only) const {
    std::vector<ProcInfo> out;
    DIR *dir = ::opendir("/proc");
    if (!dir) return out;

    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        int pid = std::atoi(ent->d_name);
        if (pid <= 1) continue;

        char status_path[64];
        std::snprintf(status_path, sizeof(status_path), "/proc/%d/status", pid);
        FILE *sf = std::fopen(status_path, "r");
        if (!sf) continue;

        int uid = -1;
        std::string name;
        char line[256];
        while (std::fgets(line, sizeof(line), sf)) {
            if (std::strncmp(line, "Name:", 5) == 0) {
                name = trim_copy(line + 5);
            } else if (std::strncmp(line, "Uid:", 4) == 0) {
                std::sscanf(line + 4, "%d", &uid);
                break;
            }
        }
        std::fclose(sf);

        if (uid < 0) continue;
        if (user_apps_only && uid < 10000) continue;

        char cmd_path[64];
        std::snprintf(cmd_path, sizeof(cmd_path), "/proc/%d/cmdline", pid);
        std::string cmd = read_small_file(cmd_path);
        if (!cmd.empty()) {
            size_t nul = cmd.find('\0');
            if (nul != std::string::npos) cmd.resize(nul);
            cmd = trim_copy(cmd);
            if (!cmd.empty()) name = cmd;
        }
        if (name.empty()) continue;
        if (user_apps_only && (name.find("com.kmem.toolkit") != std::string::npos ||
                               name.find("kmem_helper") != std::string::npos)) {
            continue;
        }

        ProcInfo pi;
        pi.pid = pid;
        pi.uid = uid;
        pi.name = std::move(name);
        out.push_back(std::move(pi));
    }
    ::closedir(dir);

    std::sort(out.begin(), out.end(), [](const ProcInfo &a, const ProcInfo &b) {
        if (a.uid != b.uid) return a.uid > b.uid;
        return a.pid < b.pid;
    });
    return out;
}

bool MemBackend::attach(int pid) {
    if (pid <= 0) return false;
    if (::kill(pid, 0) != 0 && errno == ESRCH) return false;
    if (pid_ != pid) {
        close_mem_fd();
    }
    pid_ = pid;
    return refresh_maps();
}

void MemBackend::detach() {
    close_mem_fd();
    pid_ = -1;
    cached_maps_.clear();
}

bool MemBackend::is_target_alive() const {
    if (pid_ <= 0) return false;
    if (::kill(pid_, 0) == 0) return true;
    return errno == EPERM;
}

bool MemBackend::is_process_64bit(int pid) {
    if (pid <= 0) return true;
    char exe_path[64];
    std::snprintf(exe_path, sizeof(exe_path), "/proc/%d/exe", pid);
    int fd = ::open(exe_path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        uint8_t ident[8]{};
        ssize_t n = ::read(fd, ident, sizeof(ident));
        ::close(fd);
        if (n >= 5 && ident[0] == 0x7f && ident[1] == 'E' && ident[2] == 'L' && ident[3] == 'F') {
            if (ident[4] == 1) return false; // ELFCLASS32
            if (ident[4] == 2) return true;  // ELFCLASS64
        }
    }
    auto maps = read_maps_for_pid(pid);
    for (const auto &m : maps) {
        if (m.end > 0x100000000ULL) return true;
    }
    return false;
}

std::vector<int> MemBackend::list_threads(int pid) {
    std::vector<int> tids;
    if (pid <= 0) return tids;
    char task_dir[64];
    std::snprintf(task_dir, sizeof(task_dir), "/proc/%d/task", pid);
    DIR *dir = ::opendir(task_dir);
    if (!dir) return tids;
    struct dirent *ent = nullptr;
    while ((ent = ::readdir(dir)) != nullptr) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        int tid = std::atoi(ent->d_name);
        if (tid > 0) tids.push_back(tid);
    }
    ::closedir(dir);
    std::sort(tids.begin(), tids.end());
    return tids;
}

int MemBackend::get_process_uid(int pid) {
    if (pid <= 0) return -1;
    char status_path[64];
    std::snprintf(status_path, sizeof(status_path), "/proc/%d/status", pid);
    FILE *sf = std::fopen(status_path, "r");
    if (!sf) return -1;
    int uid = -1;
    char line[256];
    while (std::fgets(line, sizeof(line), sf)) {
        if (std::strncmp(line, "Uid:", 4) == 0) {
            std::sscanf(line + 4, "%d", &uid);
            break;
        }
    }
    std::fclose(sf);
    return uid;
}

uint32_t MemBackend::classify_region(const MapRegion &reg) {
    const std::string &p = reg.path;
    if (reg.x) {
        if (p.rfind("/system/", 0) == 0 || p.rfind("/apex/", 0) == 0 ||
            p.rfind("/vendor/", 0) == 0 || p.rfind("/product/", 0) == 0 ||
            p.rfind("/system_ext/", 0) == 0 || p.rfind("/odm/", 0) == 0 ||
            p.rfind("/system_dlkm/", 0) == 0 || p.rfind("/vendor_dlkm/", 0) == 0 ||
            p == "[vdso]") {
            return REG_XS;
        }
        return REG_XA;
    }
    if (p.empty()) {
        return REG_A;
    }
    if (contains_ci(p, "dalvik") || contains_ci(p, "/art") || contains_ci(p, "jit-cache") ||
        contains_ci(p, "[anon:dalvik")) {
        return REG_JH;
    }
    if (p == "[heap]" || contains_ci(p, "libc_malloc") || contains_ci(p, "scudo") ||
        contains_ci(p, "jemalloc") || contains_ci(p, "gwp_asan") || contains_ci(p, "malloc")) {
        return REG_CA;
    }
    if (contains_ci(p, ".bss")) {
        return REG_CB;
    }
    if (contains_ci(p, ".so") || contains_ci(p, ".oat") || contains_ci(p, ".odex")) {
        return REG_CD;
    }
    if (p.rfind("[anon:", 0) == 0) {
        return REG_A;
    }
    return REG_OTHER;
}

std::vector<MapRegion> MemBackend::read_maps_for_pid(int pid) {
    std::vector<MapRegion> next;
    if (pid <= 0) return next;
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/%d/maps", pid);
    FILE *f = std::fopen(path, "r");
    if (!f) return next;

    char line[1024];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long start = 0, end = 0, offset = 0, inode = 0;
        char perms[8] = {0};
        char dev[32] = {0};
        int path_pos = 0;
        int n = std::sscanf(line, "%llx-%llx %7s %llx %31s %llu %n",
                            &start, &end, perms, &offset, dev, &inode, &path_pos);
        if (n < 6 || end <= start) continue;

        MapRegion reg;
        reg.start = static_cast<uint64_t>(start);
        reg.end = static_cast<uint64_t>(end);
        reg.offset = static_cast<uint64_t>(offset);
        reg.r = (perms[0] == 'r');
        reg.w = (perms[1] == 'w');
        reg.x = (perms[2] == 'x');
        reg.is_private = (perms[3] == 'p');
        if (path_pos > 0 && line[path_pos] != '\0') {
            reg.path = trim_copy(line + path_pos);
        }
        reg.tag = classify_region(reg);
        next.push_back(std::move(reg));
    }
    std::fclose(f);
    return next;
}

bool MemBackend::refresh_maps() const {
    if (pid_ <= 0) return false;
    auto next = read_maps_for_pid(pid_);
    if (next.empty()) return false;
    cached_maps_ = std::move(next);
    return true;
}

std::vector<MapRegion> MemBackend::get_maps(bool writable_only) const {
    refresh_maps();
    if (!writable_only) return cached_maps_;
    std::vector<MapRegion> out;
    out.reserve(cached_maps_.size());
    for (const auto &m : cached_maps_) {
        if (m.is_rw_private()) out.push_back(m);
    }
    return out;
}

uint64_t MemBackend::get_module_base(const std::string &so_name) const {
    if (so_name.empty()) return 0;
    refresh_maps();
    uint64_t lowest = 0;
    for (const auto &m : cached_maps_) {
        if (m.path.empty()) continue;
        if (m.path.find(so_name) != std::string::npos) {
            if (lowest == 0 || m.start < lowest) lowest = m.start;
        }
    }
    return lowest;
}

bool MemBackend::find_in_maps(const std::vector<MapRegion> &maps, uint64_t addr, size_t len, uint32_t *tag_out) {
    if (len == 0) return false;
    uint64_t raw = untag_addr(addr);
    uint64_t end = raw + len;
    if (end < raw) return false;
    auto it = std::upper_bound(maps.begin(), maps.end(), raw,
        [](uint64_t a, const MapRegion &r) { return a < r.start; });
    if (it == maps.begin()) return false;
    --it;
    if (raw >= it->start && end <= it->end && it->is_rw_private()) {
        if (tag_out) *tag_out = it->tag;
        return true;
    }
    return false;
}

bool MemBackend::is_addr_in_rw_private(uint64_t addr, size_t len) const {
    if (find_in_maps(cached_maps_, addr, len, nullptr)) return true;
    if (refresh_maps()) {
        return find_in_maps(cached_maps_, addr, len, nullptr);
    }
    return false;
}

uint32_t MemBackend::classify_addr(uint64_t addr) const {
    uint32_t tag = REG_OTHER;
    uint64_t raw = untag_addr(addr);
    if (!find_in_maps(cached_maps_, raw, 1, &tag)) {
        auto it = std::upper_bound(cached_maps_.begin(), cached_maps_.end(), raw,
            [](uint64_t a, const MapRegion &r) { return a < r.start; });
        if (it != cached_maps_.begin()) {
            --it;
            if (raw >= it->start && raw < it->end) tag = it->tag;
        }
    }
    return tag;
}

std::vector<MemSpan> MemBackend::get_present_spans_for_pid(int pid, const std::vector<MapRegion> &maps,
                                                            uint32_t region_mask, bool writable_only,
                                                            bool skip_shared,
                                                            size_t *skipped_pages_out,
                                                            size_t *total_pages_out) {
    std::vector<MemSpan> spans;
    if (skipped_pages_out) *skipped_pages_out = 0;
    if (total_pages_out) *total_pages_out = 0;
    if (pid <= 0) return spans;

    char pagemap_path[64];
    std::snprintf(pagemap_path, sizeof(pagemap_path), "/proc/%d/pagemap", pid);
    int pm_fd = ::open(pagemap_path, O_RDONLY | O_CLOEXEC);

    std::vector<uint64_t> pm_buf;
    if (pm_fd >= 0) {
        pm_buf.resize(PAGEMAP_BATCH_PAGES);
    }

    size_t total_pages = 0;
    size_t skipped_pages = 0;

    for (const auto &reg : maps) {
        if ((reg.tag & region_mask) == 0) continue;
        if (writable_only) {
            bool is_exec_code = reg.x && (reg.tag == REG_XA || reg.tag == REG_XS);
            if (!reg.is_rw_private() && !is_exec_code) continue;
        }
        if (!reg.r) continue;
        if (skip_shared && !reg.is_private) continue;
        if (reg.start >= reg.end) continue;

        // Skip special device/ashmem/gpu mappings that fault or have no normal RAM pages
        if (!reg.path.empty() &&
            (reg.path.rfind("/dev/", 0) == 0 || reg.path == "[vvar]" || reg.path == "[vdso]")) {
            continue;
        }

        uint64_t r_pages = (reg.end - reg.start) / KMEM_PAGE_SIZE;
        total_pages += static_cast<size_t>(r_pages);

        if (pm_fd < 0) {
            MemSpan sp;
            sp.start = reg.start;
            sp.end = reg.end;
            sp.tag = reg.tag;
            sp.r = reg.r;
            sp.w = reg.w;
            sp.x = reg.x;
            sp.is_private = reg.is_private;
            spans.push_back(sp);
            continue;
        }

        uint64_t page_start = reg.start & ~static_cast<uint64_t>(KMEM_PAGE_SIZE - 1);
        uint64_t page_end = (reg.end + KMEM_PAGE_SIZE - 1) & ~static_cast<uint64_t>(KMEM_PAGE_SIZE - 1);
        uint64_t pfn_idx = page_start / KMEM_PAGE_SIZE;
        uint64_t num_pages = (page_end - page_start) / KMEM_PAGE_SIZE;

        bool in_run = false;
        uint64_t run_start = 0;
        uint64_t run_end = 0;

        uint64_t done_pages = 0;
        while (done_pages < num_pages) {
            size_t batch = static_cast<size_t>(std::min<uint64_t>(PAGEMAP_BATCH_PAGES, num_pages - done_pages));
            uint64_t pm_off = (pfn_idx + done_pages) * sizeof(uint64_t);
            ssize_t got = pread_full(pm_fd, pm_buf.data(), batch * sizeof(uint64_t), pm_off);
            if (got < static_cast<ssize_t>(sizeof(uint64_t))) {
                // Fallback: treat remaining part of this region as present
                if (!in_run) {
                    run_start = std::max(reg.start, page_start + done_pages * KMEM_PAGE_SIZE);
                    in_run = true;
                }
                run_end = reg.end;
                break;
            }
            size_t entries = static_cast<size_t>(got) / sizeof(uint64_t);
            for (size_t i = 0; i < entries; ++i) {
                uint64_t va_s = std::max(reg.start, page_start + (done_pages + i) * KMEM_PAGE_SIZE);
                uint64_t va_e = std::min(reg.end, va_s + KMEM_PAGE_SIZE);
                bool present = (pm_buf[i] & (PM_PRESENT | PM_SWAPPED)) != 0ULL;
                if (present) {
                    if (!in_run) {
                        in_run = true;
                        run_start = va_s;
                        run_end = va_e;
                    } else if (va_s == run_end) {
                        run_end = va_e;
                    } else {
                        MemSpan sp;
                        sp.start = run_start;
                        sp.end = run_end;
                        sp.tag = reg.tag;
                        sp.r = reg.r;
                        sp.w = reg.w;
                        sp.x = reg.x;
                        sp.is_private = reg.is_private;
                        spans.push_back(sp);
                        run_start = va_s;
                        run_end = va_e;
                    }
                } else {
                    ++skipped_pages;
                    if (in_run) {
                        MemSpan sp;
                        sp.start = run_start;
                        sp.end = run_end;
                        sp.tag = reg.tag;
                        sp.r = reg.r;
                        sp.w = reg.w;
                        sp.x = reg.x;
                        sp.is_private = reg.is_private;
                        spans.push_back(sp);
                        in_run = false;
                    }
                }
            }
            done_pages += entries;
        }
        if (in_run && run_end > run_start) {
            MemSpan sp;
            sp.start = run_start;
            sp.end = run_end;
            sp.tag = reg.tag;
            sp.r = reg.r;
            sp.w = reg.w;
            sp.x = reg.x;
            sp.is_private = reg.is_private;
            spans.push_back(sp);
        }
    }

    if (pm_fd >= 0) ::close(pm_fd);
    if (skipped_pages_out) *skipped_pages_out = skipped_pages;
    if (total_pages_out) *total_pages_out = total_pages;
    return spans;
}

std::vector<MemSpan> MemBackend::get_present_spans(uint32_t region_mask, bool writable_only,
                                                   bool skip_shared,
                                                   size_t *skipped_pages_out,
                                                   size_t *total_pages_out) const {
    refresh_maps();
    return get_present_spans_for_pid(pid_, cached_maps_, region_mask, writable_only,
                                     skip_shared, skipped_pages_out, total_pages_out);
}

ssize_t MemBackend::read_mem_pid(int pid, uint64_t addr, void *buf, size_t len, int mem_fd) const {
    if (pid <= 0) return -ESRCH;
    if (!buf || len == 0) return 0;

    uint64_t target = untag_addr(addr);
    uint8_t *dst = static_cast<uint8_t *>(buf);
    size_t done = 0;

    if (has_kernel_driver()) {
        while (done < len) {
            size_t chunk = std::min<size_t>(KMEM_DRV_MAX_RW, len - done);
            struct kmem_rw_req req{};
            req.pid = static_cast<__u32>(pid);
            req.addr = target + done;
            req.buf_ptr = reinterpret_cast<__u64>(dst + done);
            req.len = static_cast<__u32>(chunk);
            if (::ioctl(drv_fd_, KMEM_IOC_READ, &req) == 0 && req.bytes_done > 0) {
                done += static_cast<size_t>(req.bytes_done);
                if (static_cast<size_t>(req.bytes_done) < chunk) break;
            } else {
                break;
            }
        }
        if (done > 0) return static_cast<ssize_t>(done);
    }

    while (done < len) {
        size_t chunk = std::min(KMEM_MAX_CHUNK, len - done);
        struct iovec local_iov{dst + done, chunk};
        struct iovec remote_iov{reinterpret_cast<void *>(target + done), chunk};
        ssize_t n = ::process_vm_readv(pid, &local_iov, 1, &remote_iov, 1, 0);
        if (n < 0) {
            if (done > 0) return static_cast<ssize_t>(done);
            int saved = errno;
            if (mem_fd >= 0) {
                ssize_t pn = pread_full(mem_fd, dst, len, target);
                if (pn >= 0) return pn;
            } else {
                char mpath[64];
                std::snprintf(mpath, sizeof(mpath), "/proc/%d/mem", pid);
                int fd = ::open(mpath, O_RDONLY | O_CLOEXEC);
                if (fd >= 0) {
                    ssize_t pn = pread_full(fd, dst, len, target);
                    ::close(fd);
                    if (pn >= 0) return pn;
                }
            }
            return -saved;
        }
        if (n == 0) break;
        done += static_cast<size_t>(n);
        if (static_cast<size_t>(n) < chunk) break;
    }
    return static_cast<ssize_t>(done);
}

ssize_t MemBackend::write_mem_pid(int pid, uint64_t addr, const void *buf, size_t len, int mem_fd) const {
    if (pid <= 0) return -ESRCH;
    if (!buf || len == 0) return 0;

    uint64_t target = untag_addr(addr);
    const uint8_t *src = static_cast<const uint8_t *>(buf);
    size_t done = 0;

    // 1. Prefer kernel driver (uses access_process_vm with FOLL_WRITE | FOLL_FORCE; handles r-xp too).
    if (has_kernel_driver()) {
        while (done < len) {
            size_t chunk = std::min<size_t>(KMEM_DRV_MAX_RW, len - done);
            struct kmem_rw_req req{};
            req.pid = static_cast<__u32>(pid);
            req.addr = target + done;
            req.buf_ptr = reinterpret_cast<__u64>(src + done);
            req.len = static_cast<__u32>(chunk);
            if (::ioctl(drv_fd_, KMEM_IOC_WRITE, &req) == 0 && req.bytes_done > 0) {
                done += static_cast<size_t>(req.bytes_done);
                if (static_cast<size_t>(req.bytes_done) < chunk) break;
            } else {
                break;
            }
        }
        if (done > 0) return static_cast<ssize_t>(done);
    }

    // 2. Fallback: process_vm_writev -> if EFAULT/EPERM (e.g. r-xp page), fallback to /proc/<pid>/mem.
    while (done < len) {
        size_t chunk = std::min(KMEM_MAX_CHUNK, len - done);
        struct iovec local_iov{const_cast<uint8_t *>(src + done), chunk};
        struct iovec remote_iov{reinterpret_cast<void *>(target + done), chunk};
        ssize_t n = ::process_vm_writev(pid, &local_iov, 1, &remote_iov, 1, 0);
        if (n < 0) {
            if (done > 0) return static_cast<ssize_t>(done);
            if (mem_fd >= 0) {
                ssize_t pn = pwrite_full(mem_fd, src, len, target);
                if (pn >= 0) return pn;
                return pn;
            } else {
                char mpath[64];
                std::snprintf(mpath, sizeof(mpath), "/proc/%d/mem", pid);
                int fd = ::open(mpath, O_RDWR | O_CLOEXEC);
                if (fd >= 0) {
                    ssize_t pn = pwrite_full(fd, src, len, target);
                    ::close(fd);
                    return pn;
                }
            }
            return -errno;
        }
        if (n == 0) break;
        done += static_cast<size_t>(n);
        if (static_cast<size_t>(n) < chunk) break;
    }
    return static_cast<ssize_t>(done);
}

ssize_t MemBackend::read_mem(uint64_t addr, void *buf, size_t len) const {
    ensure_mem_fd();
    return read_mem_pid(pid_, addr, buf, len, mem_fd_);
}

ssize_t MemBackend::write_mem(uint64_t addr, const void *buf, size_t len) const {
    ensure_mem_fd();
    return write_mem_pid(pid_, addr, buf, len, mem_fd_);
}

size_t MemBackend::read_batch(std::vector<BatchMemOp> &ops) const {
    if (pid_ <= 0 || ops.empty()) return 0;
    size_t total_ok = 0;

    if (has_kernel_driver()) {
        std::vector<kmem_batch_op> kops;
        kops.reserve(std::min<size_t>(ops.size(), KMEM_DRV_MAX_BATCH));
        for (size_t off = 0; off < ops.size(); off += KMEM_DRV_MAX_BATCH) {
            size_t cnt = std::min<size_t>(KMEM_DRV_MAX_BATCH, ops.size() - off);
            kops.resize(cnt);
            bool has_oversize = false;
            for (size_t i = 0; i < cnt; ++i) {
                kops[i].addr = untag_addr(ops[off + i].addr);
                kops[i].buf_ptr = reinterpret_cast<__u64>(ops[off + i].buf);
                kops[i].len = static_cast<__u32>(ops[off + i].len);
                kops[i].result = -1;
                if (ops[off + i].len > KMEM_DRV_BATCH_ITEM_MAX) has_oversize = true;
            }
            if (!has_oversize) {
                struct kmem_batch_req req{};
                req.pid = static_cast<__u32>(pid_);
                req.is_write = 0;
                req.count = static_cast<__u32>(cnt);
                req.ops_ptr = reinterpret_cast<__u64>(kops.data());
                if (::ioctl(drv_fd_, KMEM_IOC_BATCH_RW, &req) == 0) {
                    for (size_t i = 0; i < cnt; ++i) {
                        ops[off + i].result = kops[i].result;
                        if (kops[i].result == static_cast<__s32>(ops[off + i].len)) {
                            ++total_ok;
                        }
                    }
                    continue;
                }
            }
            for (size_t i = 0; i < cnt; ++i) {
                ops[off + i].result = read_mem(ops[off + i].addr, ops[off + i].buf, ops[off + i].len);
                if (ops[off + i].result == static_cast<ssize_t>(ops[off + i].len)) ++total_ok;
            }
        }
        return total_ok;
    }

    // Userspace fallback: multi-iovec process_vm_readv (up to IOV_BATCH_MAX per syscall).
    // Note: process_vm_readv stops at first invalid remote_iov, so fall back individually on partial batch.
    std::vector<struct iovec> liov;
    std::vector<struct iovec> riov;
    for (size_t off = 0; off < ops.size(); off += IOV_BATCH_MAX) {
        size_t cnt = std::min<size_t>(IOV_BATCH_MAX, ops.size() - off);
        liov.resize(cnt);
        riov.resize(cnt);
        size_t expected = 0;
        for (size_t i = 0; i < cnt; ++i) {
            liov[i].iov_base = ops[off + i].buf;
            liov[i].iov_len = ops[off + i].len;
            riov[i].iov_base = reinterpret_cast<void *>(untag_addr(ops[off + i].addr));
            riov[i].iov_len = ops[off + i].len;
            expected += ops[off + i].len;
        }
        ssize_t n = ::process_vm_readv(pid_, liov.data(), static_cast<unsigned long>(cnt),
                                       riov.data(), static_cast<unsigned long>(cnt), 0);
        if (n == static_cast<ssize_t>(expected)) {
            for (size_t i = 0; i < cnt; ++i) {
                ops[off + i].result = static_cast<ssize_t>(ops[off + i].len);
                ++total_ok;
            }
        } else {
            for (size_t i = 0; i < cnt; ++i) {
                ops[off + i].result = read_mem(ops[off + i].addr, ops[off + i].buf, ops[off + i].len);
                if (ops[off + i].result == static_cast<ssize_t>(ops[off + i].len)) ++total_ok;
            }
        }
    }
    return total_ok;
}

size_t MemBackend::write_batch(std::vector<BatchMemOp> &ops) const {
    if (pid_ <= 0 || ops.empty()) return 0;
    size_t total_ok = 0;

    if (has_kernel_driver()) {
        std::vector<kmem_batch_op> kops;
        kops.reserve(std::min<size_t>(ops.size(), KMEM_DRV_MAX_BATCH));
        for (size_t off = 0; off < ops.size(); off += KMEM_DRV_MAX_BATCH) {
            size_t cnt = std::min<size_t>(KMEM_DRV_MAX_BATCH, ops.size() - off);
            kops.resize(cnt);
            bool has_oversize = false;
            for (size_t i = 0; i < cnt; ++i) {
                kops[i].addr = untag_addr(ops[off + i].addr);
                kops[i].buf_ptr = reinterpret_cast<__u64>(ops[off + i].buf);
                kops[i].len = static_cast<__u32>(ops[off + i].len);
                kops[i].result = -1;
                if (ops[off + i].len > KMEM_DRV_BATCH_ITEM_MAX) has_oversize = true;
            }
            if (!has_oversize) {
                struct kmem_batch_req req{};
                req.pid = static_cast<__u32>(pid_);
                req.is_write = 1;
                req.count = static_cast<__u32>(cnt);
                req.ops_ptr = reinterpret_cast<__u64>(kops.data());
                if (::ioctl(drv_fd_, KMEM_IOC_BATCH_RW, &req) == 0) {
                    for (size_t i = 0; i < cnt; ++i) {
                        ops[off + i].result = kops[i].result;
                        if (kops[i].result == static_cast<__s32>(ops[off + i].len)) {
                            ++total_ok;
                        }
                    }
                    continue;
                }
            }
            for (size_t i = 0; i < cnt; ++i) {
                ops[off + i].result = write_mem(ops[off + i].addr, ops[off + i].buf, ops[off + i].len);
                if (ops[off + i].result == static_cast<ssize_t>(ops[off + i].len)) ++total_ok;
            }
        }
        return total_ok;
    }

    std::vector<struct iovec> liov;
    std::vector<struct iovec> riov;
    for (size_t off = 0; off < ops.size(); off += IOV_BATCH_MAX) {
        size_t cnt = std::min<size_t>(IOV_BATCH_MAX, ops.size() - off);
        liov.resize(cnt);
        riov.resize(cnt);
        size_t expected = 0;
        for (size_t i = 0; i < cnt; ++i) {
            liov[i].iov_base = ops[off + i].buf;
            liov[i].iov_len = ops[off + i].len;
            riov[i].iov_base = reinterpret_cast<void *>(untag_addr(ops[off + i].addr));
            riov[i].iov_len = ops[off + i].len;
            expected += ops[off + i].len;
        }
        ssize_t n = ::process_vm_writev(pid_, liov.data(), static_cast<unsigned long>(cnt),
                                        riov.data(), static_cast<unsigned long>(cnt), 0);
        if (n == static_cast<ssize_t>(expected)) {
            for (size_t i = 0; i < cnt; ++i) {
                ops[off + i].result = static_cast<ssize_t>(ops[off + i].len);
                ++total_ok;
            }
        } else {
            for (size_t i = 0; i < cnt; ++i) {
                ops[off + i].result = write_mem(ops[off + i].addr, ops[off + i].buf, ops[off + i].len);
                if (ops[off + i].result == static_cast<ssize_t>(ops[off + i].len)) ++total_ok;
            }
        }
    }
    return total_ok;
}

} // namespace kmem
