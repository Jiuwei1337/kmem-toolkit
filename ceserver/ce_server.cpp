#include "ce_server.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <elf.h>
#include <fcntl.h>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <zlib.h>

namespace kmem {

namespace {

// Cheat Engine ceserver protocol constants (aligned with CE 7.5/7.6)
constexpr int CESERVER_VERSION = 6;
constexpr const char *CESERVER_VER_STR = "CHEATENGINE Network 2.3";

constexpr uint8_t CMD_GETVERSION                  = 0;
constexpr uint8_t CMD_CLOSECONNECTION             = 1;
constexpr uint8_t CMD_TERMINATESERVER             = 2;
constexpr uint8_t CMD_OPENPROCESS                 = 3;
constexpr uint8_t CMD_CREATETOOLHELP32SNAPSHOT    = 4;
constexpr uint8_t CMD_PROCESS32FIRST              = 5;
constexpr uint8_t CMD_PROCESS32NEXT               = 6;
constexpr uint8_t CMD_CLOSEHANDLE                 = 7;
constexpr uint8_t CMD_VIRTUALQUERYEX              = 8;
constexpr uint8_t CMD_READPROCESSMEMORY           = 9;
constexpr uint8_t CMD_WRITEPROCESSMEMORY          = 10;
constexpr uint8_t CMD_STARTDEBUG                  = 11;
constexpr uint8_t CMD_STOPDEBUG                   = 12;
constexpr uint8_t CMD_WAITFORDEBUGEVENT           = 13;
constexpr uint8_t CMD_CONTINUEFROMDEBUGEVENT      = 14;
constexpr uint8_t CMD_SETBREAKPOINT               = 15;
constexpr uint8_t CMD_REMOVEBREAKPOINT            = 16;
constexpr uint8_t CMD_SUSPENDTHREAD               = 17;
constexpr uint8_t CMD_RESUMETHREAD                = 18;
constexpr uint8_t CMD_GETTHREADCONTEXT            = 19;
constexpr uint8_t CMD_SETTHREADCONTEXT            = 20;
constexpr uint8_t CMD_GETARCHITECTURE             = 21;
constexpr uint8_t CMD_MODULE32FIRST               = 22;
constexpr uint8_t CMD_MODULE32NEXT                = 23;
constexpr uint8_t CMD_GETSYMBOLLISTFROMFILE       = 24;
constexpr uint8_t CMD_LOADEXTENSION               = 25;
constexpr uint8_t CMD_ALLOC                       = 26;
constexpr uint8_t CMD_FREE                        = 27;
constexpr uint8_t CMD_CREATETHREAD                = 28;
constexpr uint8_t CMD_LOADMODULE                  = 29;
constexpr uint8_t CMD_SPEEDHACK_SETSPEED          = 30;
constexpr uint8_t CMD_VIRTUALQUERYEXFULL          = 31;
constexpr uint8_t CMD_GETREGIONINFO               = 32;
constexpr uint8_t CMD_GETABI                      = 33;
constexpr uint8_t CMD_SET_CONNECTION_NAME         = 34;
constexpr uint8_t CMD_CREATETOOLHELP32SNAPSHOTEX  = 35;
constexpr uint8_t CMD_CHANGEMEMORYPROTECTION      = 36;
constexpr uint8_t CMD_GETOPTIONS                  = 37;
constexpr uint8_t CMD_GETOPTIONVALUE              = 38;
constexpr uint8_t CMD_SETOPTIONVALUE              = 39;
constexpr uint8_t CMD_LOADMODULEEX                = 46;
constexpr uint8_t CMD_GETCESERVERPATH             = 44;
constexpr uint8_t CMD_ISANDROID                   = 45;
constexpr uint8_t CMD_AOBSCAN                     = 200;

constexpr uint32_t CE_TH32CS_SNAPPROCESS     = 0x2;
constexpr uint32_t CE_TH32CS_SNAPTHREAD      = 0x4;
constexpr uint32_t CE_TH32CS_SNAPMODULE      = 0x8;
constexpr uint32_t CE_TH32CS_SNAPFIRSTMODULE = 0x40000000;

constexpr uint32_t CE_PAGE_NOACCESS          = 1;
constexpr uint32_t CE_PAGE_READONLY          = 2;
constexpr uint32_t CE_PAGE_READWRITE         = 4;
constexpr uint32_t CE_PAGE_EXECUTE           = 16;
constexpr uint32_t CE_PAGE_EXECUTE_READ      = 32;
constexpr uint32_t CE_PAGE_EXECUTE_READWRITE = 64;

constexpr uint32_t CE_MEM_PRIVATE            = 131072;
constexpr uint32_t CE_MEM_MAPPED             = 262144;

constexpr uint32_t CE_VQE_PAGEDONLY          = 1;
constexpr uint32_t CE_VQE_NOSHARED           = 4;

constexpr uint32_t CE_MAX_AOB_HITS           = 200000;

#pragma pack(push, 1)

struct CeVersion {
    int32_t version;
    uint8_t stringsize;
};

struct CeCreateToolhelp32Snapshot {
    uint32_t dwFlags;
    uint32_t th32ProcessID;
};

struct CeProcessEntry {
    int32_t result;
    int32_t pid;
    int32_t processnamesize;
};

struct CeModuleEntry {
    int32_t result;
    int64_t modulebase;
    int32_t modulepart;
    int32_t modulesize;
    uint32_t modulefileoffset;
    int32_t modulenamesize;
};

struct CeVirtualQueryExInput {
    int32_t handle;
    uint64_t baseaddress;
};

struct CeVirtualQueryExOutput {
    uint8_t result;
    uint32_t protection;
    uint32_t type;
    uint64_t baseaddress;
    uint64_t size;
};

struct CeVirtualQueryExFullInput {
    int32_t handle;
    uint8_t flags;
};

struct CeRegionInfo {
    uint64_t baseaddress;
    uint64_t size;
    uint32_t protection;
    uint32_t type;
};

struct CeReadProcessMemoryInput {
    uint32_t handle;
    uint64_t address;
    uint32_t size;
    uint8_t compress;
};

struct CeWriteProcessMemoryInput {
    int32_t handle;
    int64_t address;
    int32_t size;
};

struct CeSetBreakpointInput {
    uint32_t hProcess;
    int32_t tid;
    int32_t debugreg;
    uint64_t Address;
    int32_t bptype;
    int32_t bpsize;
};

struct CeRemoveBreakpointInput {
    uint32_t hProcess;
    uint32_t tid;
    uint32_t debugreg;
    uint32_t wasWatchpoint;
};

struct CeSuspendResumeInput {
    uint32_t hProcess;
    int32_t tid;
};

struct CeDebugEvent {
    int32_t debugevent;
    int64_t threadid;
    union {
        uint64_t address;
        struct {
            uint8_t maxBreakpointCount;
            uint8_t maxWatchpointCount;
            uint8_t maxSharedBreakpoints;
        };
    };
};

struct CeContextPtRegs32 {
    uint32_t uregs[18];
};

struct CeContextFp32 {
    uint64_t fpregs[32];
    uint32_t fpscr;
};

struct CeContextPtRegs64 {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
};

struct CeContextFp64 {
    uint64_t vregs[64]; // 32 x 128-bit
    uint32_t fpsr;
    uint32_t fpcr;
    uint32_t reserved[2];
};

struct CeContextPacket {
    uint32_t structsize;
    uint32_t type;
    union {
        struct {
            CeContextPtRegs32 regs32;
            CeContextFp32 fp32;
        };
        struct {
            CeContextPtRegs64 regs;
            CeContextFp64 fp;
        };
    };
};

struct CeChangeMemoryProtection {
    uint32_t hProcess;
    uint64_t address;
    uint32_t size;
    uint32_t windowsprotection;
};

struct CeSpeedhackSetSpeedInput {
    uint32_t hProcess;
    float speed;
};

struct CeAobScanInput {
    uint32_t hProcess;
    uint64_t start;
    uint64_t end;
    int32_t inc;
    int32_t protection;
    int32_t scansize;
};

#pragma pack(pop)

struct ModuleRecord {
    uint64_t base = 0;
    uint32_t size = 0;
    uint32_t file_offset = 0;
    int32_t part = 0;
    std::string name;
};

struct ProcessHandleData {
    int pid = 0;
    int uid = -1;
    bool is_64bit = true;
    int mem_fd = -1;
    bool is_debugged = false;
};

struct SnapshotData {
    uint32_t flags = 0;
    std::vector<ProcInfo> procs;
    size_t proc_idx = 0;
    std::vector<ModuleRecord> mods;
    size_t mod_idx = 0;
    std::vector<int> tids;
};

enum class HandleKind {
    None = 0,
    Process,
    Snapshot,
};

struct HandleSlot {
    HandleKind kind = HandleKind::None;
    ProcessHandleData *proc = nullptr;
    SnapshotData *snap = nullptr;
};

bool recvall(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t got = 0;
    while (got < len) {
        ssize_t n = ::recv(fd, p + got, len - got, MSG_WAITALL);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool sendall(int fd, const void *buf, size_t len, int flags = 0) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(fd, p + sent, len - sent, flags);
        if (n == 0) return false;
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool sendstring16(int fd, const char *str, int flags = 0) {
    uint16_t len = str ? static_cast<uint16_t>(std::strlen(str)) : 0;
    if (!sendall(fd, &len, sizeof(len), len ? MSG_MORE : flags)) return false;
    if (len > 0) {
        if (!sendall(fd, str, len, flags)) return false;
    }
    return true;
}

bool send_i32(int fd, int32_t v, int flags = 0) {
    return sendall(fd, &v, sizeof(v), flags);
}

bool send_u32(int fd, uint32_t v, int flags = 0) {
    return sendall(fd, &v, sizeof(v), flags);
}

bool send_u64(int fd, uint64_t v, int flags = 0) {
    return sendall(fd, &v, sizeof(v), flags);
}

bool recvstring16(int fd, std::string &out) {
    uint16_t len = 0;
    if (!recvall(fd, &len, sizeof(len))) return false;
    out.resize(len);
    if (len > 0) {
        if (!recvall(fd, &out[0], len)) return false;
    }
    return true;
}

uint32_t map_protection_to_win(bool r, bool w, bool x) {
    if (!r && !w && !x) return CE_PAGE_NOACCESS;
    if (x) {
        if (w) return CE_PAGE_EXECUTE_READWRITE;
        if (r) return CE_PAGE_EXECUTE_READ;
        return CE_PAGE_EXECUTE;
    }
    if (w) return CE_PAGE_READWRITE;
    if (r) return CE_PAGE_READONLY;
    return CE_PAGE_NOACCESS;
}

uint32_t map_type_to_win(bool is_private) {
    return is_private ? CE_MEM_PRIVATE : CE_MEM_MAPPED;
}

bool write_proc_uid_speed(const std::string &cmd) {
    int fd = ::open("/proc/uid_speed", O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = ::write(fd, cmd.data(), cmd.size());
    ::close(fd);
    return n == static_cast<ssize_t>(cmd.size());
}

bool ensure_uid_speed_loaded() {
    if (::access("/proc/uid_speed", F_OK) == 0) return true;
    const char *candidates[] = {
        "/data/1/uid_speed.ko",
        "/data/local/tmp/uid_speed.ko",
    };
    for (const char *p : candidates) {
        if (::access(p, R_OK) == 0) {
            std::string cmd = std::string("insmod ") + p + " >/dev/null 2>&1";
            if (std::system(cmd.c_str()) == 0 && ::access("/proc/uid_speed", F_OK) == 0) {
                return true;
            }
        }
    }
    return false;
}

struct ServerState {
    MemBackend &backend;
    bool verbose = false;
    int opt_paged_only = 1;
    int opt_use_drv = 1;
    std::atomic<bool> *stop_flag = nullptr;
    int listen_fd = -1;

    std::mutex handle_mu;
    int32_t next_handle = 1;
    std::unordered_map<int32_t, HandleSlot> handles;

    std::mutex dbg_mu;
    int dbg_pid = 0;
    uint32_t dbg_handle = 0;
    std::deque<CeDebugEvent> pending_events;
    std::unordered_map<int32_t, kmem_wp_event> tid_contexts;
    kmem_wp_event last_context{};
    bool has_last_context = false;

    explicit ServerState(MemBackend &b) : backend(b) {}

    int32_t alloc_process_handle(int pid) {
        if (pid <= 0) return 0;
        if (::kill(pid, 0) != 0 && errno == ESRCH) return 0;
        auto *pd = new ProcessHandleData();
        pd->pid = pid;
        pd->uid = MemBackend::get_process_uid(pid);
        pd->is_64bit = MemBackend::is_process_64bit(pid);
        char mpath[64];
        std::snprintf(mpath, sizeof(mpath), "/proc/%d/mem", pid);
        pd->mem_fd = ::open(mpath, O_RDWR | O_CLOEXEC);
        if (pd->mem_fd < 0) pd->mem_fd = ::open(mpath, O_RDONLY | O_CLOEXEC);

        std::lock_guard<std::mutex> lk(handle_mu);
        int32_t h = next_handle++;
        if (h <= 0) h = next_handle = 1;
        HandleSlot slot;
        slot.kind = HandleKind::Process;
        slot.proc = pd;
        handles[h] = slot;
        return h;
    }

    int32_t alloc_snapshot_handle(SnapshotData *sd) {
        std::lock_guard<std::mutex> lk(handle_mu);
        int32_t h = next_handle++;
        if (h <= 0) h = next_handle = 1;
        HandleSlot slot;
        slot.kind = HandleKind::Snapshot;
        slot.snap = sd;
        handles[h] = slot;
        return h;
    }

    bool get_process_copy(int32_t h, ProcessHandleData &out) {
        std::lock_guard<std::mutex> lk(handle_mu);
        auto it = handles.find(h);
        if (it == handles.end() || it->second.kind != HandleKind::Process || !it->second.proc) return false;
        out = *it->second.proc;
        return true;
    }

    SnapshotData *get_snapshot(int32_t h) {
        std::lock_guard<std::mutex> lk(handle_mu);
        auto it = handles.find(h);
        if (it == handles.end() || it->second.kind != HandleKind::Snapshot) return nullptr;
        return it->second.snap;
    }

    void close_handle(int32_t h) {
        HandleSlot slot;
        {
            std::lock_guard<std::mutex> lk(handle_mu);
            auto it = handles.find(h);
            if (it == handles.end()) return;
            slot = it->second;
            handles.erase(it);
        }
        if (slot.kind == HandleKind::Process && slot.proc) {
            if (slot.proc->mem_fd >= 0) ::close(slot.proc->mem_fd);
            delete slot.proc;
        } else if (slot.kind == HandleKind::Snapshot && slot.snap) {
            delete slot.snap;
        }
    }

    std::vector<ModuleRecord> build_module_list(int pid, bool first_only) {
        std::vector<ModuleRecord> mods;
        auto maps = MemBackend::read_maps_for_pid(pid);
        std::unordered_map<std::string, size_t> by_name;
        char mpath[64];
        std::snprintf(mpath, sizeof(mpath), "/proc/%d/mem", pid);
        int mem_fd = ::open(mpath, O_RDONLY | O_CLOEXEC);

        for (const auto &m : maps) {
            if (m.path.empty()) continue;
            if (m.path == "[heap]" || m.path.rfind("/dev/", 0) == 0) continue;
            std::string name = m.path;
            if (name != "[vdso]") {
                for (char &c : name) {
                    if (c == '[' || c == ']') c = '_';
                }
            }

            auto found = by_name.find(name);
            if (found != by_name.end()) {
                ModuleRecord &rec = mods[found->second];
                if (m.end > rec.base && (m.end - rec.base) <= 0x20000000ULL) {
                    uint64_t span = m.end - rec.base;
                    if (span > rec.size) rec.size = static_cast<uint32_t>(span);
                }
                continue;
            }

            uint8_t ident[8]{};
            ssize_t n = backend.read_mem_pid(pid, m.start, ident, sizeof(ident), mem_fd);
            if (n < 4 || ident[0] != ELFMAG0 || ident[1] != ELFMAG1 ||
                ident[2] != ELFMAG2 || ident[3] != ELFMAG3) {
                continue;
            }

            ModuleRecord rec;
            rec.base = m.start;
            rec.size = static_cast<uint32_t>(std::min<uint64_t>(m.end - m.start, 0x20000000ULL));
            rec.file_offset = static_cast<uint32_t>(m.offset);
            rec.part = 0;
            rec.name = name;
            by_name[name] = mods.size();
            mods.push_back(std::move(rec));

            if (first_only) break;
        }
        if (mem_fd >= 0) ::close(mem_fd);
        return mods;
    }

    int start_debug(uint32_t hProcess) {
        ProcessHandleData pd;
        if (!get_process_copy(static_cast<int32_t>(hProcess), pd)) return 0;
        if (!backend.has_kernel_driver()) return 0;

        DriverInfo info = backend.driver_info();
        if (!info.available || !info.has_step_fix) return 0;

        std::lock_guard<std::mutex> lk(dbg_mu);
        backend.wp_clear();
        pending_events.clear();
        tid_contexts.clear();
        has_last_context = false;
        dbg_pid = pd.pid;
        dbg_handle = hProcess;

        CeDebugEvent ev_proc{};
        ev_proc.debugevent = -2; // CreateProcess
        ev_proc.threadid = pd.pid;
        ev_proc.maxBreakpointCount = static_cast<uint8_t>(std::min<uint32_t>(info.num_brps, 8));
        ev_proc.maxWatchpointCount = static_cast<uint8_t>(std::min<uint32_t>(info.num_wrps, 8));
        ev_proc.maxSharedBreakpoints = 0;
        pending_events.push_back(ev_proc);

        auto tids = MemBackend::list_threads(pd.pid);
        for (int tid : tids) {
            CeDebugEvent ev_thr{};
            ev_thr.debugevent = -1; // CreateThread
            ev_thr.threadid = tid;
            pending_events.push_back(ev_thr);
        }

        if (verbose) {
            std::printf("[ce] StartDebug pid=%d brps=%u wrps=%u threads=%zu\n",
                        pd.pid, info.num_brps, info.num_wrps, tids.size());
        }
        return 1;
    }

    int stop_debug(uint32_t /*hProcess*/) {
        std::lock_guard<std::mutex> lk(dbg_mu);
        backend.wp_clear();
        pending_events.clear();
        tid_contexts.clear();
        has_last_context = false;
        dbg_pid = 0;
        dbg_handle = 0;
        return 1;
    }

    int set_breakpoint(const CeSetBreakpointInput &sb) {
        ProcessHandleData pd;
        if (!get_process_copy(static_cast<int32_t>(sb.hProcess), pd)) return 0;
        if (!backend.has_kernel_driver()) return 0;

        uint32_t slot = 0;
        if (sb.bptype == 0) {
            if (sb.debugreg < 0 || sb.debugreg >= 8) return 0;
            slot = 8u + static_cast<uint32_t>(sb.debugreg);
        } else {
            if (sb.debugreg < 0 || sb.debugreg >= 8) return 0;
            slot = static_cast<uint32_t>(sb.debugreg);
        }

        uint32_t attached = 0;
        int err = 0;
        bool ok = backend.wp_add(pd.pid, sb.tid, slot,
                                 static_cast<uint32_t>(sb.bptype),
                                 static_cast<uint32_t>(sb.bpsize),
                                 sb.Address, &attached, &err);
        if (verbose) {
            std::printf("[ce] SetBreakpoint pid=%d tid=%d slot=%u addr=0x%llx type=%d size=%d -> ok=%d attached=%u err=%d\n",
                        pd.pid, sb.tid, slot, static_cast<unsigned long long>(sb.Address),
                        sb.bptype, sb.bpsize, ok ? 1 : 0, attached, err);
        }
        return ok ? 1 : 0;
    }

    int remove_breakpoint(const CeRemoveBreakpointInput &rb) {
        if (!backend.has_kernel_driver()) return 0;
        uint32_t slot = rb.wasWatchpoint ? rb.debugreg : (8u + rb.debugreg);
        if (slot >= KMEM_DRV_MAX_WP_SLOTS) return 0;
        bool ok = backend.wp_del(slot);
        if (verbose) {
            std::printf("[ce] RemoveBreakpoint slot=%u wp=%u -> %d\n",
                        slot, rb.wasWatchpoint, ok ? 1 : 0);
        }
        return ok ? 1 : 0;
    }

    int wait_for_debug_event(uint32_t /*hProcess*/, int32_t timeout_ms, CeDebugEvent &out) {
        {
            std::lock_guard<std::mutex> lk(dbg_mu);
            if (!pending_events.empty()) {
                out = pending_events.front();
                pending_events.pop_front();
                return 1;
            }
        }
        if (!backend.has_kernel_driver()) {
            if (timeout_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(std::min(timeout_ms, 50)));
            return 0;
        }

        uint32_t to = (timeout_ms < 0) ? 200u : static_cast<uint32_t>(std::min(timeout_ms, 500));
        std::vector<kmem_wp_event> evts;
        int n = backend.wp_poll(to, evts, 64, nullptr);
        if (n <= 0) return 0;

        std::lock_guard<std::mutex> lk(dbg_mu);
        for (const auto &ke : evts) {
            tid_contexts[static_cast<int32_t>(ke.tid)] = ke;
            last_context = ke;
            has_last_context = true;

            CeDebugEvent de{};
            de.debugevent = SIGTRAP;
            de.threadid = static_cast<int64_t>(ke.tid);
            de.address = ke.watched_addr ? ke.watched_addr : ke.hit_addr;
            pending_events.push_back(de);
        }
        if (pending_events.empty()) return 0;
        out = pending_events.front();
        pending_events.pop_front();
        return 1;
    }

    bool get_thread_context(int32_t tid, CeContextPacket &pkt) {
        std::lock_guard<std::mutex> lk(dbg_mu);
        const kmem_wp_event *src = nullptr;
        auto it = tid_contexts.find(tid);
        if (it != tid_contexts.end()) {
            src = &it->second;
        } else if (has_last_context) {
            src = &last_context;
        }
        if (!src) return false;

        std::memset(&pkt, 0, sizeof(pkt));
        if (src->is_compat) {
            pkt.type = 2; // ARM32
            pkt.structsize = static_cast<uint32_t>(offsetof(CeContextPacket, fp32) + sizeof(CeContextFp32));
            for (int i = 0; i < 13; ++i) pkt.regs32.uregs[i] = static_cast<uint32_t>(src->regs[i]);
            pkt.regs32.uregs[13] = static_cast<uint32_t>(src->sp);
            pkt.regs32.uregs[14] = static_cast<uint32_t>(src->regs[14]);
            pkt.regs32.uregs[15] = static_cast<uint32_t>(src->pc);
            pkt.regs32.uregs[16] = static_cast<uint32_t>(src->pstate);
            pkt.regs32.uregs[17] = static_cast<uint32_t>(src->regs[0]);
        } else {
            pkt.type = 3; // AArch64
            pkt.structsize = static_cast<uint32_t>(offsetof(CeContextPacket, fp) + sizeof(CeContextFp64));
            std::memcpy(pkt.regs.regs, src->regs, sizeof(pkt.regs.regs));
            pkt.regs.sp = src->sp;
            pkt.regs.pc = src->pc;
            pkt.regs.pstate = src->pstate;
        }
        return true;
    }
};

void handle_options_cmd(int sock, uint8_t cmd, ServerState &st) {
    if (cmd == CMD_GETOPTIONS) {
        uint16_t count = 2;
        sendall(sock, &count, sizeof(count), MSG_MORE);

        // Option 1: paged_only
        char v1[16];
        std::snprintf(v1, sizeof(v1), "%d", st.opt_paged_only);
        sendstring16(sock, "optPagedOnly", MSG_MORE);
        sendstring16(sock, nullptr, MSG_MORE);
        sendstring16(sock, "Skip uncommitted zero pages via /proc/pid/pagemap (recommended)", MSG_MORE);
        sendstring16(sock, nullptr, MSG_MORE);
        sendstring16(sock, v1, MSG_MORE);
        send_i32(sock, 1, MSG_MORE); // boolean

        // Option 2: kernel driver
        char v2[16];
        std::snprintf(v2, sizeof(v2), "%d", st.opt_use_drv);
        sendstring16(sock, "optUseKernelDrv", MSG_MORE);
        sendstring16(sock, nullptr, MSG_MORE);
        sendstring16(sock, "Use /dev/kmem_drv kernel driver for memory R/W and HW watchpoints", MSG_MORE);
        sendstring16(sock, nullptr, MSG_MORE);
        sendstring16(sock, v2, MSG_MORE);
        send_i32(sock, 1, 0);
    } else if (cmd == CMD_GETOPTIONVALUE) {
        std::string name;
        if (!recvstring16(sock, name)) return;
        if (name == "optPagedOnly") {
            sendstring16(sock, st.opt_paged_only ? "1" : "0", 0);
        } else if (name == "optUseKernelDrv") {
            sendstring16(sock, st.opt_use_drv ? "1" : "0", 0);
        } else {
            sendstring16(sock, nullptr, 0);
        }
    } else if (cmd == CMD_SETOPTIONVALUE) {
        std::string name, val;
        if (!recvstring16(sock, name) || !recvstring16(sock, val)) return;
        int iv = std::atoi(val.c_str()) ? 1 : 0;
        if (name == "optPagedOnly") {
            st.opt_paged_only = iv;
        } else if (name == "optUseKernelDrv") {
            st.opt_use_drv = iv;
            st.backend.set_use_kernel_driver(iv != 0);
        }
    }
}

bool send_compressed_read(int sock, const uint8_t *data, uint32_t uncompressed_size, int level) {
    constexpr size_t ZBLOCK = 64 * 1024;
    if (uncompressed_size == 0) {
        uint32_t z = 0;
        if (!send_u32(sock, z, MSG_MORE)) return false;
        return send_u32(sock, z, 0);
    }
    int zlvl = (level < 1 || level > 9) ? 1 : level;
    uLongf bound = ::compressBound(uncompressed_size);
    std::vector<uint8_t> comp(bound);

    z_stream strm{};
    if (::deflateInit(&strm, zlvl) != Z_OK) {
        uint32_t z = 0;
        send_u32(sock, z, MSG_MORE);
        return send_u32(sock, z, 0);
    }
    strm.next_in = const_cast<Bytef *>(data);
    strm.avail_in = uncompressed_size;
    strm.next_out = comp.data();
    strm.avail_out = static_cast<uInt>(comp.size());

    int zr = ::deflate(&strm, Z_FINISH);
    while (zr == Z_OK && strm.avail_out == 0) {
        size_t old_sz = comp.size();
        comp.resize(old_sz + ZBLOCK);
        strm.next_out = comp.data() + old_sz;
        strm.avail_out = static_cast<uInt>(ZBLOCK);
        zr = ::deflate(&strm, Z_FINISH);
    }
    uint32_t compressed_size = static_cast<uint32_t>(strm.total_out);
    ::deflateEnd(&strm);

    if (zr != Z_STREAM_END) {
        uint32_t z = 0;
        send_u32(sock, z, MSG_MORE);
        return send_u32(sock, z, 0);
    }

    if (!send_u32(sock, uncompressed_size, MSG_MORE)) return false;
    if (!send_u32(sock, compressed_size, MSG_MORE)) return false;
    return sendall(sock, comp.data(), compressed_size, 0);
}

bool dispatch_command(int sock, uint8_t cmd, ServerState &st, std::string &conn_name, int32_t &dbg_proc_handle) {
    switch (cmd) {
        case CMD_GETVERSION: {
            uint8_t slen = static_cast<uint8_t>(std::strlen(CESERVER_VER_STR));
            std::vector<uint8_t> pkt(sizeof(CeVersion) + slen);
            auto *ver = reinterpret_cast<CeVersion *>(pkt.data());
            ver->version = CESERVER_VERSION;
            ver->stringsize = slen;
            std::memcpy(pkt.data() + sizeof(CeVersion), CESERVER_VER_STR, slen);
            return sendall(sock, pkt.data(), pkt.size(), 0);
        }

        case CMD_SET_CONNECTION_NAME: {
            uint32_t nlen = 0;
            if (!recvall(sock, &nlen, sizeof(nlen))) return false;
            if (nlen > 4096) return false;
            conn_name.resize(nlen);
            if (nlen > 0 && !recvall(sock, &conn_name[0], nlen)) return false;
            if (st.verbose) std::printf("[ce] connection name: %s\n", conn_name.c_str());
            return true;
        }

        case CMD_GETABI: {
            uint8_t abi = 1; // unix/linux
            return sendall(sock, &abi, sizeof(abi), 0);
        }

        case CMD_ISANDROID: {
            uint8_t is_android = 1;
            return sendall(sock, &is_android, sizeof(is_android), 0);
        }

        case CMD_GETCESERVERPATH: {
            return sendstring16(sock, "/data/1/", 0);
        }

        case CMD_GETARCHITECTURE: {
            uint32_t h = 0;
            if (!recvall(sock, &h, sizeof(h))) return false;
            uint8_t arch = 3; // ARM64
            ProcessHandleData pd;
            if (st.get_process_copy(static_cast<int32_t>(h), pd)) {
                arch = pd.is_64bit ? 3 : 2;
            }
            return sendall(sock, &arch, sizeof(arch), 0);
        }

        case CMD_CLOSECONNECTION: {
            return false;
        }

        case CMD_TERMINATESERVER: {
            if (st.stop_flag) st.stop_flag->store(true);
            if (st.listen_fd >= 0) ::shutdown(st.listen_fd, SHUT_RDWR);
            return false;
        }

        case CMD_OPENPROCESS: {
            int32_t pid = 0;
            if (!recvall(sock, &pid, sizeof(pid))) return false;
            int32_t h = st.alloc_process_handle(pid);
            if (st.verbose) std::printf("[ce] OpenProcess(%d) -> handle=%d\n", pid, h);
            return send_i32(sock, h, 0);
        }

        case CMD_CLOSEHANDLE: {
            int32_t h = 0;
            if (!recvall(sock, &h, sizeof(h))) return false;
            st.close_handle(h);
            return send_i32(sock, 1, 0);
        }

        case CMD_CREATETOOLHELP32SNAPSHOTEX:
        case CMD_CREATETOOLHELP32SNAPSHOT: {
            CeCreateToolhelp32Snapshot params{};
            if (!recvall(sock, &params, sizeof(params))) return false;

            if (cmd == CMD_CREATETOOLHELP32SNAPSHOTEX) {
                if ((params.dwFlags & CE_TH32CS_SNAPTHREAD) == CE_TH32CS_SNAPTHREAD) {
                    auto tids = MemBackend::list_threads(static_cast<int>(params.th32ProcessID));
                    int32_t cnt = static_cast<int32_t>(tids.size());
                    if (!send_i32(sock, cnt, cnt > 0 ? MSG_MORE : 0)) return false;
                    if (cnt > 0) {
                        if (!sendall(sock, tids.data(), tids.size() * sizeof(int32_t), 0)) return false;
                    }
                    return true;
                }
                if ((params.dwFlags & CE_TH32CS_SNAPMODULE) == CE_TH32CS_SNAPMODULE) {
                    bool first_only = (params.dwFlags & CE_TH32CS_SNAPFIRSTMODULE) != 0;
                    auto mods = st.build_module_list(static_cast<int>(params.th32ProcessID), first_only);
                    std::vector<uint8_t> stream;
                    stream.reserve(65536);
                    for (const auto &m : mods) {
                        int32_t nlen = static_cast<int32_t>(m.name.size());
                        CeModuleEntry me{};
                        me.result = 1;
                        me.modulebase = static_cast<int64_t>(m.base);
                        me.modulepart = m.part;
                        me.modulesize = static_cast<int32_t>(m.size);
                        me.modulefileoffset = m.file_offset;
                        me.modulenamesize = nlen;
                        size_t cur = stream.size();
                        stream.resize(cur + sizeof(CeModuleEntry) + static_cast<size_t>(nlen));
                        std::memcpy(stream.data() + cur, &me, sizeof(CeModuleEntry));
                        if (nlen > 0) {
                            std::memcpy(stream.data() + cur + sizeof(CeModuleEntry), m.name.data(), static_cast<size_t>(nlen));
                        }
                    }
                    CeModuleEntry eol{};
                    eol.result = 0;
                    size_t cur = stream.size();
                    stream.resize(cur + sizeof(CeModuleEntry));
                    std::memcpy(stream.data() + cur, &eol, sizeof(CeModuleEntry));
                    return sendall(sock, stream.data(), stream.size(), 0);
                }
            }

            auto *sd = new SnapshotData();
            sd->flags = params.dwFlags;
            if ((params.dwFlags & CE_TH32CS_SNAPPROCESS) != 0) {
                sd->procs = st.backend.list_processes(false);
            } else if ((params.dwFlags & (CE_TH32CS_SNAPMODULE | CE_TH32CS_SNAPFIRSTMODULE)) != 0) {
                bool first_only = (params.dwFlags & CE_TH32CS_SNAPFIRSTMODULE) != 0;
                sd->mods = st.build_module_list(static_cast<int>(params.th32ProcessID), first_only);
            }
            int32_t sh = st.alloc_snapshot_handle(sd);
            return send_i32(sock, sh, 0);
        }

        case CMD_PROCESS32FIRST:
        case CMD_PROCESS32NEXT: {
            int32_t sh = 0;
            if (!recvall(sock, &sh, sizeof(sh))) return false;
            SnapshotData *sd = st.get_snapshot(sh);
            if (!sd) {
                CeProcessEntry empty{};
                return sendall(sock, &empty, sizeof(empty), 0);
            }
            if (cmd == CMD_PROCESS32FIRST) sd->proc_idx = 0;
            if (sd->proc_idx >= sd->procs.size()) {
                CeProcessEntry empty{};
                return sendall(sock, &empty, sizeof(empty), 0);
            }
            const auto &p = sd->procs[sd->proc_idx++];
            int32_t nlen = static_cast<int32_t>(p.name.size());
            std::vector<uint8_t> pkt(sizeof(CeProcessEntry) + static_cast<size_t>(nlen));
            auto *pe = reinterpret_cast<CeProcessEntry *>(pkt.data());
            pe->result = 1;
            pe->pid = p.pid;
            pe->processnamesize = nlen;
            if (nlen > 0) std::memcpy(pkt.data() + sizeof(CeProcessEntry), p.name.data(), static_cast<size_t>(nlen));
            return sendall(sock, pkt.data(), pkt.size(), 0);
        }

        case CMD_MODULE32FIRST:
        case CMD_MODULE32NEXT: {
            int32_t sh = 0;
            if (!recvall(sock, &sh, sizeof(sh))) return false;
            SnapshotData *sd = st.get_snapshot(sh);
            if (!sd) {
                CeModuleEntry empty{};
                return sendall(sock, &empty, sizeof(empty), 0);
            }
            if (cmd == CMD_MODULE32FIRST) sd->mod_idx = 0;
            if (sd->mod_idx >= sd->mods.size()) {
                CeModuleEntry empty{};
                return sendall(sock, &empty, sizeof(empty), 0);
            }
            const auto &m = sd->mods[sd->mod_idx++];
            int32_t nlen = static_cast<int32_t>(m.name.size());
            std::vector<uint8_t> pkt(sizeof(CeModuleEntry) + static_cast<size_t>(nlen));
            auto *me = reinterpret_cast<CeModuleEntry *>(pkt.data());
            me->result = 1;
            me->modulebase = static_cast<int64_t>(m.base);
            me->modulepart = m.part;
            me->modulesize = static_cast<int32_t>(m.size);
            me->modulefileoffset = m.file_offset;
            me->modulenamesize = nlen;
            if (nlen > 0) std::memcpy(pkt.data() + sizeof(CeModuleEntry), m.name.data(), static_cast<size_t>(nlen));
            return sendall(sock, pkt.data(), pkt.size(), 0);
        }

        case CMD_VIRTUALQUERYEX:
        case CMD_GETREGIONINFO: {
            CeVirtualQueryExInput in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            CeVirtualQueryExOutput out{};
            std::string mapsline;

            ProcessHandleData pd;
            if (st.get_process_copy(in.handle, pd)) {
                uint64_t addr = untag_addr(in.baseaddress);
                auto maps = MemBackend::read_maps_for_pid(pd.pid);
                const MapRegion *hit = nullptr;
                const MapRegion *next_reg = nullptr;
                for (const auto &m : maps) {
                    if (addr >= m.start && addr < m.end) {
                        hit = &m;
                        break;
                    }
                    if (m.start > addr) {
                        next_reg = &m;
                        break;
                    }
                }
                if (hit) {
                    out.result = 1;
                    out.baseaddress = hit->start;
                    out.size = hit->end - hit->start;
                    out.protection = map_protection_to_win(hit->r, hit->w, hit->x);
                    out.type = map_type_to_win(hit->is_private);
                    mapsline = hit->path.empty() ? "[anon]" : hit->path;
                    if (mapsline.size() > 200) mapsline.resize(200);
                } else if (next_reg && next_reg->start > addr) {
                    out.result = 1;
                    out.baseaddress = addr;
                    out.size = next_reg->start - addr;
                    out.protection = CE_PAGE_NOACCESS;
                    out.type = 0;
                }
            }

            if (cmd == CMD_VIRTUALQUERYEX) {
                return sendall(sock, &out, sizeof(out), 0);
            }
            if (!sendall(sock, &out, sizeof(out), MSG_MORE)) return false;
            uint8_t mlen = static_cast<uint8_t>(std::min<size_t>(mapsline.size(), 255));
            if (!sendall(sock, &mlen, sizeof(mlen), mlen ? MSG_MORE : 0)) return false;
            if (mlen > 0) return sendall(sock, mapsline.data(), mlen, 0);
            return true;
        }

        case CMD_VIRTUALQUERYEXFULL: {
            CeVirtualQueryExFullInput in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            ProcessHandleData pd;
            if (!st.get_process_copy(in.handle, pd)) {
                uint32_t zero = 0;
                return send_u32(sock, zero, 0);
            }

            auto maps = MemBackend::read_maps_for_pid(pd.pid);
            bool paged_only = ((in.flags & CE_VQE_PAGEDONLY) != 0) || (st.opt_paged_only != 0);
            bool skip_shared = (in.flags & CE_VQE_NOSHARED) != 0;

            std::vector<CeRegionInfo> regions;
            if (paged_only) {
                auto spans = MemBackend::get_present_spans_for_pid(
                    pd.pid, maps, REG_ALL, false, skip_shared, nullptr, nullptr);
                regions.reserve(spans.size());
                for (const auto &sp : spans) {
                    CeRegionInfo ri{};
                    ri.baseaddress = sp.start;
                    ri.size = sp.size();
                    ri.protection = map_protection_to_win(sp.r, sp.w, sp.x);
                    ri.type = map_type_to_win(sp.is_private);
                    regions.push_back(ri);
                }
            } else {
                regions.reserve(maps.size());
                for (const auto &m : maps) {
                    if (!m.r) continue;
                    if (skip_shared && !m.is_private) continue;
                    if (!m.path.empty() && m.path.rfind("/dev/", 0) == 0) continue;
                    CeRegionInfo ri{};
                    ri.baseaddress = m.start;
                    ri.size = m.size();
                    ri.protection = map_protection_to_win(m.r, m.w, m.x);
                    ri.type = map_type_to_win(m.is_private);
                    regions.push_back(ri);
                }
            }

            uint32_t count = static_cast<uint32_t>(regions.size());
            if (!send_u32(sock, count, count > 0 ? MSG_MORE : 0)) return false;
            if (count > 0) {
                return sendall(sock, regions.data(), regions.size() * sizeof(CeRegionInfo), 0);
            }
            return true;
        }

        case CMD_READPROCESSMEMORY: {
            CeReadProcessMemoryInput in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            uint32_t req_sz = std::min<uint32_t>(in.size, 32U * 1024U * 1024U);
            std::vector<uint8_t> buf(req_sz);
            int32_t got = 0;

            ProcessHandleData pd;
            if (req_sz > 0 && st.get_process_copy(static_cast<int32_t>(in.handle), pd)) {
                ssize_t n = st.backend.read_mem_pid(pd.pid, in.address, buf.data(), req_sz, pd.mem_fd);
                if (n > 0) got = static_cast<int32_t>(n);
            }

            if (in.compress) {
                return send_compressed_read(sock, buf.data(), static_cast<uint32_t>(got), in.compress);
            }
            if (!send_i32(sock, got, got > 0 ? MSG_MORE : 0)) return false;
            if (got > 0) {
                return sendall(sock, buf.data(), static_cast<size_t>(got), 0);
            }
            return true;
        }

        case CMD_WRITEPROCESSMEMORY: {
            CeWriteProcessMemoryInput in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            if (in.size < 0 || in.size > 32 * 1024 * 1024) return false;
            std::vector<uint8_t> buf(static_cast<size_t>(in.size));
            if (in.size > 0 && !recvall(sock, buf.data(), buf.size())) return false;

            int32_t written = 0;
            ProcessHandleData pd;
            if (in.size > 0 && st.get_process_copy(in.handle, pd)) {
                ssize_t n = st.backend.write_mem_pid(pd.pid, static_cast<uint64_t>(in.address),
                                                     buf.data(), buf.size(), pd.mem_fd);
                if (n > 0) written = static_cast<int32_t>(n);
            }
            return send_i32(sock, written, 0);
        }

        case CMD_CHANGEMEMORYPROTECTION: {
            CeChangeMemoryProtection in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            uint32_t ok = 0;
            uint32_t old_prot = CE_PAGE_READWRITE;
            ProcessHandleData pd;
            if (st.get_process_copy(static_cast<int32_t>(in.hProcess), pd)) {
                auto maps = MemBackend::read_maps_for_pid(pd.pid);
                uint64_t addr = untag_addr(in.address);
                for (const auto &m : maps) {
                    if (addr >= m.start && addr < m.end) {
                        old_prot = map_protection_to_win(m.r, m.w, m.x);
                        ok = 1;
                        break;
                    }
                }
            }
            if (!send_u32(sock, ok, MSG_MORE)) return false;
            return send_u32(sock, old_prot, 0);
        }

        case CMD_STARTDEBUG: {
            uint32_t h = 0;
            if (!recvall(sock, &h, sizeof(h))) return false;
            int32_t r = st.start_debug(h);
            if (r) dbg_proc_handle = static_cast<int32_t>(h);
            return send_i32(sock, r, 0);
        }

        case CMD_STOPDEBUG: {
            uint32_t h = 0;
            if (!recvall(sock, &h, sizeof(h))) return false;
            int32_t r = st.stop_debug(h);
            dbg_proc_handle = 0;
            return send_i32(sock, r, 0);
        }

        case CMD_WAITFORDEBUGEVENT: {
            struct {
                uint32_t pHandle;
                int32_t timeout;
            } __attribute__((packed)) wfd{};
            if (!recvall(sock, &wfd, sizeof(wfd))) return false;
            CeDebugEvent ev{};
            int32_t r = st.wait_for_debug_event(wfd.pHandle, wfd.timeout, ev);
            if (!send_i32(sock, r, r ? MSG_MORE : 0)) return false;
            if (r) return sendall(sock, &ev, sizeof(ev), 0);
            return true;
        }

        case CMD_CONTINUEFROMDEBUGEVENT: {
            struct {
                uint32_t pHandle;
                int32_t tid;
                int32_t ignore;
            } __attribute__((packed)) cfd{};
            if (!recvall(sock, &cfd, sizeof(cfd))) return false;
            return send_i32(sock, 1, 0);
        }

        case CMD_SETBREAKPOINT: {
            CeSetBreakpointInput sb{};
            if (!recvall(sock, &sb, sizeof(sb))) return false;
            return send_i32(sock, st.set_breakpoint(sb), 0);
        }

        case CMD_REMOVEBREAKPOINT: {
            CeRemoveBreakpointInput rb{};
            if (!recvall(sock, &rb, sizeof(rb))) return false;
            return send_i32(sock, st.remove_breakpoint(rb), 0);
        }

        case CMD_SUSPENDTHREAD:
        case CMD_RESUMETHREAD: {
            CeSuspendResumeInput sr{};
            if (!recvall(sock, &sr, sizeof(sr))) return false;
            return send_i32(sock, 1, 0);
        }

        case CMD_GETTHREADCONTEXT: {
            struct {
                uint32_t hProcess;
                uint32_t tid;
            } __attribute__((packed)) gtc{};
            if (!recvall(sock, &gtc, sizeof(gtc))) return false;
            CeContextPacket pkt{};
            uint32_t ok = st.get_thread_context(static_cast<int32_t>(gtc.tid), pkt) ? 1u : 0u;
            if (!ok) return send_u32(sock, ok, 0);
            if (!send_u32(sock, ok, MSG_MORE)) return false;
            if (!send_u32(sock, pkt.structsize, MSG_MORE)) return false;
            return sendall(sock, &pkt, pkt.structsize, 0);
        }

        case CMD_SETTHREADCONTEXT: {
            struct {
                uint32_t hProcess;
                uint32_t tid;
                uint32_t structsize;
            } __attribute__((packed)) stc{};
            if (!recvall(sock, &stc, sizeof(stc))) return false;
            if (stc.structsize > 8192) return false;
            if (stc.structsize > 0) {
                std::vector<uint8_t> tmp(stc.structsize);
                if (!recvall(sock, tmp.data(), tmp.size())) return false;
            }
            return send_u32(sock, 1, 0);
        }

        case CMD_SPEEDHACK_SETSPEED: {
            CeSpeedhackSetSpeedInput sp{};
            if (!recvall(sock, &sp, sizeof(sp))) return false;
            uint32_t ok = 0;
            ProcessHandleData pd;
            if (st.get_process_copy(static_cast<int32_t>(sp.hProcess), pd) && pd.uid >= 0) {
                if (ensure_uid_speed_loaded()) {
                    float spd = sp.speed;
                    if (spd < 0.001f) spd = 0.001f;
                    if (spd > 10000.0f) spd = 10000.0f;
                    int milli = static_cast<int>(std::lround(spd * 1000.0f));
                    char cmd_buf[128];
                    if (std::fabs(spd - 1.0f) < 0.005f) {
                        std::snprintf(cmd_buf, sizeof(cmd_buf), "off");
                    } else {
                        std::snprintf(cmd_buf, sizeof(cmd_buf), "uid %d scale %d", pd.uid, milli);
                    }
                    if (write_proc_uid_speed(cmd_buf)) ok = 1;
                }
            }
            return send_u32(sock, ok, 0);
        }

        case CMD_GETSYMBOLLISTFROMFILE: {
            struct {
                uint32_t fileoffset;
                uint32_t symbolpathsize;
            } __attribute__((packed)) in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            if (in.symbolpathsize > 16384) return false;
            if (in.symbolpathsize > 0) {
                std::string p(in.symbolpathsize, '\0');
                if (!recvall(sock, &p[0], in.symbolpathsize)) return false;
            }
            return send_u64(sock, 0ULL, 0);
        }

        case CMD_LOADEXTENSION: {
            uint32_t h = 0;
            if (!recvall(sock, &h, sizeof(h))) return false;
            return send_i32(sock, 0, 0);
        }

        case CMD_ALLOC: {
            struct {
                uint32_t hProcess;
                uint64_t preferedBase;
                uint32_t size;
                uint32_t windowsprotection;
            } __attribute__((packed)) in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            return send_u64(sock, 0ULL, 0);
        }

        case CMD_FREE: {
            struct {
                uint32_t hProcess;
                uint64_t address;
                uint32_t size;
            } __attribute__((packed)) in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            return send_u32(sock, 0, 0);
        }

        case CMD_CREATETHREAD: {
            struct {
                uint32_t hProcess;
                uint64_t startaddress;
                uint64_t parameter;
            } __attribute__((packed)) in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            return send_u32(sock, 0, 0);
        }

        case CMD_LOADMODULE: {
            struct {
                uint32_t hProcess;
                uint32_t len;
            } __attribute__((packed)) in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            if (in.len > 16384) return false;
            if (in.len > 0) {
                std::string s(in.len, '\0');
                if (!recvall(sock, &s[0], in.len)) return false;
            }
            return send_u32(sock, 0, 0);
        }

        case CMD_LOADMODULEEX: {
            struct {
                uint32_t hProcess;
                uint64_t dlopen;
                uint32_t len;
            } __attribute__((packed)) in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            if (in.len > 16384) return false;
            if (in.len > 0) {
                std::string s(in.len, '\0');
                if (!recvall(sock, &s[0], in.len)) return false;
            }
            return send_u64(sock, 0ULL, 0);
        }

        case CMD_GETOPTIONS:
        case CMD_GETOPTIONVALUE:
        case CMD_SETOPTIONVALUE: {
            handle_options_cmd(sock, cmd, st);
            return true;
        }

        case CMD_AOBSCAN: {
            CeAobScanInput in{};
            if (!recvall(sock, &in, sizeof(in))) return false;
            if (in.scansize <= 0 || in.scansize > 4096) return false;
            size_t plen = static_cast<size_t>(in.scansize);
            std::vector<uint8_t> raw(plen * 2);
            if (!recvall(sock, raw.data(), raw.size())) return false;
            const uint8_t *pat = raw.data();
            const uint8_t *mask = raw.data() + plen;

            std::vector<uint64_t> hits;
            ProcessHandleData pd;
            if (st.get_process_copy(static_cast<int32_t>(in.hProcess), pd)) {
                auto maps = MemBackend::read_maps_for_pid(pd.pid);
                auto spans = MemBackend::get_present_spans_for_pid(
                    pd.pid, maps, REG_ALL, false, false, nullptr, nullptr);
                size_t step = (in.inc > 0) ? static_cast<size_t>(in.inc) : 1;
                std::vector<uint8_t> buf;
                for (const auto &sp : spans) {
                    if (sp.end <= in.start || sp.start >= in.end) continue;
                    uint64_t lo = std::max(sp.start, in.start);
                    uint64_t hi = std::min(sp.end, in.end);
                    if (hi - lo < plen) continue;
                    uint64_t pos = lo;
                    while (pos < hi && hits.size() < CE_MAX_AOB_HITS) {
                        size_t chunk = static_cast<size_t>(std::min<uint64_t>(KMEM_MAX_CHUNK, hi - pos));
                        buf.resize(chunk);
                        ssize_t got = st.backend.read_mem_pid(pd.pid, pos, buf.data(), chunk, pd.mem_fd);
                        if (got >= static_cast<ssize_t>(plen)) {
                            size_t limit = static_cast<size_t>(got) - plen;
                            for (size_t off = 0; off <= limit; off += step) {
                                bool match = true;
                                for (size_t k = 0; k < plen; ++k) {
                                    if (mask[k] && buf[off + k] != pat[k]) {
                                        match = false;
                                        break;
                                    }
                                }
                                if (match) {
                                    hits.push_back(pos + off);
                                    if (hits.size() >= CE_MAX_AOB_HITS) break;
                                }
                            }
                        }
                        if (chunk < KMEM_MAX_CHUNK || pos + chunk >= hi) break;
                        pos += chunk - (plen - 1);
                    }
                }
            }

            int32_t ret = static_cast<int32_t>(hits.size());
            if (!send_i32(sock, ret, ret > 0 ? MSG_MORE : 0)) return false;
            if (ret > 0) return sendall(sock, hits.data(), hits.size() * sizeof(uint64_t), 0);
            return true;
        }

        default: {
            if (st.verbose) std::printf("[ce] unsupported command: %u\n", cmd);
            return false;
        }
    }
}

void client_thread_fn(int sock, ServerState *st) {
    std::string conn_name;
    int32_t dbg_proc_handle = 0;
    uint8_t cmd = 0;

    while (!st->stop_flag->load()) {
        if (!recvall(sock, &cmd, 1)) break;
        if (!dispatch_command(sock, cmd, *st, conn_name, dbg_proc_handle)) break;
    }

    if (dbg_proc_handle != 0) {
        st->stop_debug(static_cast<uint32_t>(dbg_proc_handle));
    }
    ::close(sock);
}

} // namespace

CeServer::CeServer(MemBackend &backend) : backend_(backend) {}

CeServer::~CeServer() {
    request_stop();
}

void CeServer::request_stop() {
    stop_flag_.store(true);
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
}

bool CeServer::start_and_serve(const CeServerConfig &cfg) {
    std::signal(SIGPIPE, SIG_IGN);
    stop_flag_.store(false);

    int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        std::perror("socket");
        return false;
    }

    int opt = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(cfg.port);
    addr.sin_addr.s_addr = cfg.bind_all ? INADDR_ANY : htonl(INADDR_LOOPBACK);

    if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
        std::perror("bind");
        ::close(s);
        return false;
    }
    if (::listen(s, 32) != 0) {
        std::perror("listen");
        ::close(s);
        return false;
    }
    listen_fd_ = s;

    ServerState state(backend_);
    state.verbose = cfg.verbose;
    state.opt_paged_only = cfg.default_paged_only ? 1 : 0;
    state.opt_use_drv = backend_.has_kernel_driver() ? 1 : 0;
    state.stop_flag = &stop_flag_;
    state.listen_fd = s;

    DriverInfo dinfo = backend_.driver_info();
    std::printf("KMem CE Server listening on %s:%u (driver=%s, brps=%u, wrps=%u, step_fix=%d, paged_only=%d)\n",
                cfg.bind_all ? "0.0.0.0" : "127.0.0.1",
                cfg.port,
                dinfo.available ? "kmem_drv" : "userspace",
                dinfo.num_brps,
                dinfo.num_wrps,
                dinfo.has_step_fix ? 1 : 0,
                state.opt_paged_only);
    std::fflush(stdout);

    while (!stop_flag_.load()) {
        sockaddr_in cli{};
        socklen_t clen = sizeof(cli);
        int cs = ::accept(s, reinterpret_cast<sockaddr *>(&cli), &clen);
        if (cs < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int nodelay = 1;
        ::setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        std::thread(client_thread_fn, cs, &state).detach();
    }

    backend_.wp_clear();
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    return true;
}

} // namespace kmem
