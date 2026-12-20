#include "freezer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <sys/stat.h>

namespace kmem {

FreezerEngine::FreezerEngine(MemBackend &backend) : backend_(backend) {}

FreezerEngine::~FreezerEngine() {
    stop();
}

void FreezerEngine::start() {
    std::lock_guard<std::mutex> lk(mu_);
    if (started_) return;
    running_ = true;
    started_ = true;
    worker_ = std::thread(&FreezerEngine::worker_loop, this);
}

void FreezerEngine::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!started_) return;
        running_ = false;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lk(mu_);
    started_ = false;
}

void FreezerEngine::set_interval_ms(int ms) {
    if (ms < 20) ms = 20;
    if (ms > 2000) ms = 2000;
    {
        std::lock_guard<std::mutex> lk(mu_);
        interval_ms_ = ms;
    }
    cv_.notify_all();
}

int FreezerEngine::interval_ms() const {
    std::lock_guard<std::mutex> lk(mu_);
    return interval_ms_;
}

int FreezerEngine::add_item(uint64_t addr, ValueType type, const std::string &name,
                            const std::string &val_str, bool frozen,
                            const EncSpec &enc) {
    EncSpec enc_copy = enc;
    if (enc_copy.mode == EncMode::XorRelAddr) {
        uint64_t kbuf = 0;
        uint64_t kaddr = static_cast<uint64_t>(static_cast<int64_t>(addr) + enc_copy.key_off);
        size_t sz = value_type_size(type);
        if (backend_.read_mem(kaddr, &kbuf, sz) == static_cast<ssize_t>(sz)) {
            enc_copy.key = kbuf & enc_mask_for_type(type);
        }
    }

    uint64_t plain_raw = 0;
    if (!parse_value_bytes(type, val_str, plain_raw)) {
        uint64_t live_raw = 0;
        size_t sz = value_type_size(type);
        backend_.read_mem(addr, &live_raw, sz);
        plain_raw = decode_enc_raw(type, enc_copy, live_raw & enc_mask_for_type(type));
    }
    plain_raw &= enc_mask_for_type(type);
    uint64_t raw = encode_enc_val(type, enc_copy, plain_raw);

    std::lock_guard<std::mutex> lk(mu_);
    for (auto &it : items_) {
        if (it.addr == addr && it.type == type) {
            if (!name.empty()) it.name = name;
            it.enc = enc_copy;
            it.plain_raw = plain_raw;
            it.raw_val = raw;
            it.val_str = format_value_bytes(type, plain_raw);
            it.live_val = it.val_str;
            it.frozen = frozen;
            return it.id;
        }
    }
    SavedItem si;
    si.id = next_id_++;
    si.addr = addr;
    si.type = type;
    si.name = name.empty() ? ("Var_" + std::to_string(si.id)) : name;
    si.enc = enc_copy;
    si.plain_raw = plain_raw;
    si.raw_val = raw;
    si.val_str = format_value_bytes(type, plain_raw);
    si.live_val = si.val_str;
    si.frozen = frozen;
    items_.push_back(std::move(si));
    int ret = items_.back().id;
    if (frozen && !started_) {
        running_ = true;
        started_ = true;
        worker_ = std::thread(&FreezerEngine::worker_loop, this);
    }
    cv_.notify_all();
    return ret;
}

bool FreezerEngine::remove_item(int id) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = std::remove_if(items_.begin(), items_.end(), [id](const SavedItem &s) { return s.id == id; });
    if (it == items_.end()) return false;
    items_.erase(it, items_.end());
    return true;
}

bool FreezerEngine::update_item(int id, const std::string *name, const std::string *val_str, const int *frozen) {
    bool wake = false;
    bool need_start = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        bool found = false;
        for (auto &it : items_) {
            if (it.id != id) continue;
            found = true;
            if (name && !name->empty()) it.name = *name;
            if (val_str) {
                uint64_t plain_raw = 0;
                if (!parse_value_bytes(it.type, *val_str, plain_raw)) return false;
                plain_raw &= enc_mask_for_type(it.type);
                if (it.enc.mode == EncMode::XorRelAddr) {
                    uint64_t kbuf = 0;
                    uint64_t kaddr = static_cast<uint64_t>(static_cast<int64_t>(it.addr) + it.enc.key_off);
                    size_t sz = value_type_size(it.type);
                    if (backend_.read_mem(kaddr, &kbuf, sz) == static_cast<ssize_t>(sz)) {
                        it.enc.key = kbuf & enc_mask_for_type(it.type);
                    }
                }
                it.plain_raw = plain_raw;
                it.raw_val = encode_enc_val(it.type, it.enc, plain_raw);
                it.val_str = format_value_bytes(it.type, plain_raw);
                backend_.write_mem(it.addr, &it.raw_val, value_type_size(it.type));
            }
            if (frozen) {
                it.frozen = (*frozen != 0);
                if (it.frozen && !started_) need_start = true;
                wake = true;
            }
            break;
        }
        if (!found) return false;
        if (need_start) {
            running_ = true;
            started_ = true;
            worker_ = std::thread(&FreezerEngine::worker_loop, this);
        }
    }
    if (wake) cv_.notify_all();
    return true;
}

void FreezerEngine::set_all_frozen(bool frozen) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto &it : items_) it.frozen = frozen;
        if (frozen && !started_ && !items_.empty()) {
            running_ = true;
            started_ = true;
            worker_ = std::thread(&FreezerEngine::worker_loop, this);
        }
    }
    cv_.notify_all();
}

void FreezerEngine::clear() {
    std::lock_guard<std::mutex> lk(mu_);
    items_.clear();
}

std::vector<SavedItem> FreezerEngine::list_items() {
    std::vector<SavedItem> snap;
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap = items_;
    }
    if (snap.empty()) return snap;

    std::vector<uint64_t> bufs(snap.size(), 0);
    std::vector<BatchMemOp> ops(snap.size());
    for (size_t i = 0; i < snap.size(); ++i) {
        ops[i].addr = snap[i].addr;
        ops[i].buf = &bufs[i];
        ops[i].len = value_type_size(snap[i].type);
    }
    backend_.read_batch(ops);

    std::vector<size_t> rel_idxs;
    for (size_t i = 0; i < snap.size(); ++i) {
        if (snap[i].enc.mode == EncMode::XorRelAddr) rel_idxs.push_back(i);
    }
    if (!rel_idxs.empty()) {
        std::vector<uint64_t> kbufs(rel_idxs.size(), 0);
        std::vector<BatchMemOp> kops(rel_idxs.size());
        for (size_t j = 0; j < rel_idxs.size(); ++j) {
            const auto &it = snap[rel_idxs[j]];
            kops[j].addr = static_cast<uint64_t>(static_cast<int64_t>(it.addr) + it.enc.key_off);
            kops[j].buf = &kbufs[j];
            kops[j].len = value_type_size(it.type);
            kops[j].result = -1;
        }
        backend_.read_batch(kops);
        for (size_t j = 0; j < rel_idxs.size(); ++j) {
            if (kops[j].result == static_cast<ssize_t>(kops[j].len)) {
                size_t idx = rel_idxs[j];
                snap[idx].enc.key = kbufs[j] & enc_mask_for_type(snap[idx].type);
            }
        }
    }

    for (size_t i = 0; i < snap.size(); ++i) {
        if (ops[i].result == static_cast<ssize_t>(ops[i].len)) {
            uint64_t raw = bufs[i] & enc_mask_for_type(snap[i].type);
            uint64_t dec = decode_enc_raw(snap[i].type, snap[i].enc, raw);
            snap[i].live_val = format_value_bytes(snap[i].type, dec);
        } else {
            snap[i].live_val = "?";
        }
    }
    return snap;
}

void FreezerEngine::worker_loop() {
    std::unique_lock<std::mutex> lk(mu_);
    std::vector<SavedItem> targets;
    std::vector<BatchMemOp> ops;
    while (running_) {
        int wait_ms = interval_ms_;
        targets.clear();
        for (const auto &it : items_) {
            if (it.frozen) targets.push_back(it);
        }
        lk.unlock();

        if (!targets.empty() && backend_.is_target_alive()) {
            std::vector<size_t> rel_idxs;
            for (size_t i = 0; i < targets.size(); ++i) {
                if (targets[i].enc.mode == EncMode::XorRelAddr) rel_idxs.push_back(i);
            }
            if (!rel_idxs.empty()) {
                std::vector<uint64_t> kbufs(rel_idxs.size(), 0);
                std::vector<BatchMemOp> kops(rel_idxs.size());
                for (size_t j = 0; j < rel_idxs.size(); ++j) {
                    const auto &t = targets[rel_idxs[j]];
                    kops[j].addr = static_cast<uint64_t>(static_cast<int64_t>(t.addr) + t.enc.key_off);
                    kops[j].buf = &kbufs[j];
                    kops[j].len = value_type_size(t.type);
                    kops[j].result = -1;
                }
                backend_.read_batch(kops);
                for (size_t j = 0; j < rel_idxs.size(); ++j) {
                    if (kops[j].result == static_cast<ssize_t>(kops[j].len)) {
                        size_t idx = rel_idxs[j];
                        targets[idx].enc.key = kbufs[j] & enc_mask_for_type(targets[idx].type);
                        targets[idx].raw_val = encode_enc_val(targets[idx].type, targets[idx].enc, targets[idx].plain_raw);
                    }
                }
            }
            ops.resize(targets.size());
            for (size_t i = 0; i < targets.size(); ++i) {
                ops[i].addr = targets[i].addr;
                ops[i].buf = &targets[i].raw_val;
                ops[i].len = value_type_size(targets[i].type);
                ops[i].result = -1;
            }
            backend_.write_batch(ops);
        }

        lk.lock();
        if (!running_) break;
        cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [this]() { return !running_; });
    }
}

bool FreezerEngine::radar_snapshot(uint64_t center_addr, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not alive";
        return false;
    }
    auto maps = backend_.get_maps(true);
    uint64_t ucenter = untag_addr(center_addr);
    const MapRegion *hit = nullptr;
    for (const auto &m : maps) {
        if (ucenter >= m.start && ucenter < m.end) {
            hit = &m;
            break;
        }
    }
    if (!hit) {
        err_out = "center address not in writable rw-p region";
        return false;
    }

    uint64_t lo = (ucenter > 4096) ? std::max(hit->start, ucenter - 4096) : hit->start;
    uint64_t hi = std::min(hit->end, ucenter + 4096);
    if (hi <= lo) {
        err_out = "empty radar window";
        return false;
    }
    size_t len = static_cast<size_t>(hi - lo);
    std::vector<uint8_t> buf(len);
    ssize_t got = backend_.read_mem(lo, buf.data(), len);
    if (got <= 0) {
        err_out = "read_mem failed for radar window";
        return false;
    }
    buf.resize(static_cast<size_t>(got));

    radar_base_ = lo;
    radar_center_ = ucenter;
    radar_buf_ = std::move(buf);
    return true;
}

std::vector<RadarChange> FreezerEngine::radar_diff(std::string &err_out) {
    std::vector<RadarChange> changes;
    if (radar_buf_.empty()) {
        err_out = "take radar snapshot first";
        return changes;
    }
    std::vector<uint8_t> cur(radar_buf_.size());
    ssize_t got = backend_.read_mem(radar_base_, cur.data(), radar_buf_.size());
    if (got < 4) {
        err_out = "failed to re-read radar window";
        return changes;
    }
    size_t limit = static_cast<size_t>(got) & ~size_t(3);
    for (size_t off = 0; off + 4 <= limit; off += 4) {
        if (std::memcmp(radar_buf_.data() + off, cur.data() + off, 4) != 0) {
            RadarChange ch;
            uint64_t addr = radar_base_ + off;
            ch.addr = addr;
            ch.offset = static_cast<int32_t>(static_cast<int64_t>(addr) - static_cast<int64_t>(radar_center_));
            std::memcpy(&ch.old_i32, radar_buf_.data() + off, 4);
            std::memcpy(&ch.new_i32, cur.data() + off, 4);
            std::memcpy(&ch.old_f32, radar_buf_.data() + off, 4);
            std::memcpy(&ch.new_f32, cur.data() + off, 4);
            changes.push_back(ch);
        }
    }
    return changes;
}

std::vector<SubPtrHit> FreezerEngine::radar_sub_pointers(uint64_t center_addr, std::string &err_out) {
    std::vector<SubPtrHit> hits;
    if (!backend_.is_target_alive()) {
        err_out = "target process not alive";
        return hits;
    }
    auto maps = backend_.get_maps(true);
    uint64_t ucenter = untag_addr(center_addr);
    const MapRegion *parent_reg = nullptr;
    for (const auto &m : maps) {
        if (ucenter >= m.start && ucenter < m.end) {
            parent_reg = &m;
            break;
        }
    }
    if (!parent_reg) {
        err_out = "center address not in rw-p region";
        return hits;
    }

    bool is64 = MemBackend::is_process_64bit(backend_.target_pid());
    size_t ptr_sz = is64 ? 8 : 4;
    uint64_t align_mask = static_cast<uint64_t>(ptr_sz - 1);

    uint64_t lo = (ucenter > 512) ? std::max(parent_reg->start, ucenter - 512) : parent_reg->start;
    lo = (lo + align_mask) & ~align_mask;
    uint64_t hi = std::min(parent_reg->end, ucenter + 512);
    if (hi <= lo || (hi - lo) < ptr_sz) {
        err_out = "window too small";
        return hits;
    }

    size_t len = static_cast<size_t>(hi - lo);
    std::vector<uint8_t> win(len);
    ssize_t got = backend_.read_mem(lo, win.data(), len);
    if (got < static_cast<ssize_t>(ptr_sz)) {
        err_out = "failed reading parent +/-512B window";
        return hits;
    }

    size_t limit = static_cast<size_t>(got) & ~(ptr_sz - 1);
    uint32_t heap_mask = REG_A | REG_CA | REG_JH | REG_OTHER;
    for (size_t off = 0; off + ptr_sz <= limit; off += ptr_sz) {
        uint64_t ptr = 0;
        if (is64) {
            std::memcpy(&ptr, win.data() + off, 8);
        } else {
            uint32_t p32 = 0;
            std::memcpy(&p32, win.data() + off, 4);
            ptr = p32;
        }
        uint64_t uptr = untag_addr(ptr);
        if (uptr < 0x10000ULL) continue;
        if (!backend_.is_addr_in_rw_private(uptr, 32)) continue;
        uint32_t tag = backend_.classify_addr(uptr);
        if ((tag & heap_mask) == 0) continue;

        uint8_t child_buf[32];
        if (backend_.read_mem(uptr, child_buf, sizeof(child_buf)) != static_cast<ssize_t>(sizeof(child_buf))) {
            continue;
        }
        SubPtrHit hit;
        hit.offset_in_parent = static_cast<int32_t>(static_cast<int64_t>(lo + off) - static_cast<int64_t>(ucenter));
        hit.ptr_addr = uptr;
        hit.region_tag = tag;
        for (int k = 0; k < 4; ++k) {
            std::memcpy(&hit.i32[k], child_buf + k * 4, 4);
            std::memcpy(&hit.f32[k], child_buf + k * 4, 4);
        }
        hits.push_back(hit);
    }
    return hits;
}

namespace {

std::string basename_of_path(const std::string &path) {
    size_t slash = path.rfind('/');
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

bool is_user_module_path(const std::string &p) {
    if (p.empty() || p[0] == '[') return false;
    if (p.rfind("/system/", 0) == 0 || p.rfind("/apex/", 0) == 0 ||
        p.rfind("/vendor/", 0) == 0 || p.rfind("/product/", 0) == 0 ||
        p.rfind("/system_ext/", 0) == 0 || p.rfind("/odm/", 0) == 0 ||
        p.rfind("/system_dlkm/", 0) == 0 || p.rfind("/vendor_dlkm/", 0) == 0 ||
        p.rfind("/dev/", 0) == 0 || p.rfind("/memfd:", 0) == 0) {
        return false;
    }
    std::string base = basename_of_path(p);
    if (base == "libc.so" || base == "libart.so" || base == "libm.so" ||
        base == "libdl.so" || base == "libstdc++.so" || base == "libc++.so") {
        return false;
    }
    auto ends_with = [&](const char *suf) {
        size_t sl = std::strlen(suf);
        return p.size() >= sl && p.compare(p.size() - sl, sl, suf) == 0;
    };
    if (ends_with(".odex") || ends_with(".vdex") || ends_with(".oat") ||
        ends_with(".apk") || ends_with(".art") || ends_with(".dex") ||
        ends_with(".ttf") || ends_with(".otf") || ends_with(".jar")) {
        return false;
    }
    return true;
}

uint64_t read_ptr_from_buf(const uint8_t *p, bool is64) {
    if (is64) {
        uint64_t v = 0;
        std::memcpy(&v, p, 8);
        return untag_addr(v);
    }
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return static_cast<uint64_t>(v);
}

void save_ptr_chains_file(const std::string &save_path, const std::vector<PtrChainHit> &hits) {
    size_t slash = save_path.rfind('/');
    if (slash != std::string::npos) {
        ::mkdir(save_path.substr(0, slash).c_str(), 0755);
    }
    std::ofstream ofs(save_path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) return;
    for (const auto &h : hits) {
        ofs << h.module_name << '\t' << std::hex << h.base_offset << '\t';
        for (size_t i = 0; i < h.offsets.size(); ++i) {
            if (i > 0) ofs << ',';
            ofs << std::hex << h.offsets[i];
        }
        ofs << '\n';
    }
}

} // namespace

std::vector<PtrChainHit> FreezerEngine::ptr_scan(uint64_t target_addr, uint64_t max_offset, int max_depth,
                                                 const std::string &save_path, std::string &err_out) {
    std::vector<PtrChainHit> hits;
    if (!backend_.is_target_alive()) {
        err_out = "target process not alive";
        return hits;
    }
    uint64_t utarget = untag_addr(target_addr);
    if (utarget < 0x10000ULL) {
        err_out = "invalid target address";
        return hits;
    }
    if (max_offset < 0x100ULL) max_offset = 0x100ULL;
    if (max_offset > 0x4000ULL) max_offset = 0x4000ULL;
    if (max_depth < 1) max_depth = 1;
    if (max_depth > 2) max_depth = 2;

    bool is64 = MemBackend::is_process_64bit(backend_.target_pid());
    size_t ptr_sz = is64 ? 8 : 4;
    auto maps = backend_.get_maps(false);

    struct StaticSeg {
        std::string mod_name;
        uint64_t mod_base = 0;
        uint64_t start = 0;
        uint64_t end = 0;
    };

    std::map<std::string, uint64_t> mod_bases;
    for (const auto &m : maps) {
        if (!is_user_module_path(m.path)) continue;
        std::string name = basename_of_path(m.path);
        auto it = mod_bases.find(name);
        if (it == mod_bases.end() || m.start < it->second) {
            mod_bases[name] = m.start;
        }
    }

    std::vector<StaticSeg> static_segs;
    std::string last_mod;
    uint64_t last_base = 0;
    uint64_t last_end = 0;
    for (const auto &m : maps) {
        if (m.is_rw_private() && is_user_module_path(m.path)) {
            std::string name = basename_of_path(m.path);
            uint64_t base = mod_bases[name];
            static_segs.push_back({name, base, m.start, m.end});
            last_mod = name;
            last_base = base;
            last_end = m.end;
        } else if (m.is_rw_private() && !last_mod.empty() && m.start == last_end &&
                   (m.path == "[anon:.bss]" || m.path.empty())) {
            static_segs.push_back({last_mod, last_base, m.start, m.end});
            last_end = m.end;
        } else if (m.start != last_end) {
            last_mod.clear();
            last_end = 0;
        }
    }

    if (static_segs.empty()) {
        err_out = "no writable module static/.bss segments found";
        return hits;
    }

    const size_t kMaxRawHits = 500;
    // Level 1: static_seg -> target
    std::vector<uint8_t> buf;
    for (const auto &seg : static_segs) {
        uint64_t pos = seg.start;
        while (pos < seg.end && hits.size() < kMaxRawHits) {
            size_t len = static_cast<size_t>(std::min<uint64_t>(KMEM_MAX_CHUNK, seg.end - pos));
            if (len < ptr_sz) break;
            buf.resize(len);
            ssize_t got = backend_.read_mem(pos, buf.data(), len);
            if (got >= static_cast<ssize_t>(ptr_sz)) {
                size_t lim = static_cast<size_t>(got) & ~(ptr_sz - 1);
                for (size_t off = 0; off + ptr_sz <= lim; off += ptr_sz) {
                    uint64_t p = read_ptr_from_buf(buf.data() + off, is64);
                    if (p >= 0x10000ULL && p <= utarget && (utarget - p) <= max_offset) {
                        PtrChainHit h;
                        h.module_name = seg.mod_name;
                        h.base_offset = (pos + off) - seg.mod_base;
                        h.offsets.push_back(utarget - p);
                        h.resolved_addr = utarget;
                        hits.push_back(std::move(h));
                        if (hits.size() >= kMaxRawHits) break;
                    }
                }
            }
            pos += len;
        }
    }

    // Level 2: static_seg -> mid -> target
    if (max_depth >= 2 && hits.size() < kMaxRawHits) {
        struct MidRef {
            uint64_t addr;
            uint64_t off_to_target;
        };
        auto spans = backend_.get_present_spans(REG_A | REG_CA | REG_CD | REG_CB | REG_OTHER, true, false);
        struct Chunk { uint64_t start; uint64_t end; };
        std::vector<Chunk> chunks;
        for (const auto &sp : spans) {
            uint64_t p = sp.start;
            while (p < sp.end) {
                uint64_t len = std::min<uint64_t>(KMEM_MAX_CHUNK, sp.end - p);
                chunks.push_back({p, p + len});
                p += len;
            }
        }

        const size_t kMaxMids = 80000;
        unsigned hw = std::thread::hardware_concurrency();
        unsigned nthreads = static_cast<unsigned>(std::min<size_t>(std::min<unsigned>(6u, std::max<unsigned>(1u, hw)),
                                                                     std::max<size_t>(1, chunks.size())));
        std::vector<std::vector<MidRef>> local_mids(nthreads);
        std::atomic<size_t> next_idx{0};
        std::atomic<size_t> total_mids{0};

        auto worker = [&](unsigned tid) {
            std::vector<uint8_t> wbuf;
            auto &out = local_mids[tid];
            while (total_mids.load(std::memory_order_relaxed) < kMaxMids) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= chunks.size()) break;
                const auto &ck = chunks[idx];
                size_t len = static_cast<size_t>(ck.end - ck.start);
                if (len < ptr_sz) continue;
                wbuf.resize(len);
                ssize_t got = backend_.read_mem(ck.start, wbuf.data(), len);
                if (got < static_cast<ssize_t>(ptr_sz)) continue;
                size_t lim = static_cast<size_t>(got) & ~(ptr_sz - 1);
                for (size_t off = 0; off + ptr_sz <= lim; off += ptr_sz) {
                    uint64_t p = read_ptr_from_buf(wbuf.data() + off, is64);
                    if (p >= 0x10000ULL && p <= utarget && (utarget - p) <= max_offset) {
                        out.push_back({untag_addr(ck.start + off), utarget - p});
                        if (total_mids.fetch_add(1, std::memory_order_relaxed) >= kMaxMids) break;
                    }
                }
            }
        };

        if (nthreads <= 1) {
            if (!chunks.empty()) worker(0);
        } else {
            std::vector<std::thread> ths;
            ths.reserve(nthreads);
            for (unsigned t = 0; t < nthreads; ++t) ths.emplace_back(worker, t);
            for (auto &th : ths) th.join();
        }

        std::vector<MidRef> mids;
        for (auto &v : local_mids) {
            mids.insert(mids.end(), v.begin(), v.end());
            std::vector<MidRef>().swap(v);
        }
        std::sort(mids.begin(), mids.end(), [](const MidRef &a, const MidRef &b) {
            return a.addr < b.addr;
        });

        if (!mids.empty()) {
            for (const auto &seg : static_segs) {
                uint64_t pos = seg.start;
                while (pos < seg.end && hits.size() < kMaxRawHits) {
                    size_t len = static_cast<size_t>(std::min<uint64_t>(KMEM_MAX_CHUNK, seg.end - pos));
                    if (len < ptr_sz) break;
                    buf.resize(len);
                    ssize_t got = backend_.read_mem(pos, buf.data(), len);
                    if (got >= static_cast<ssize_t>(ptr_sz)) {
                        size_t lim = static_cast<size_t>(got) & ~(ptr_sz - 1);
                        for (size_t off = 0; off + ptr_sz <= lim && hits.size() < kMaxRawHits; off += ptr_sz) {
                            uint64_t p2 = read_ptr_from_buf(buf.data() + off, is64);
                            if (p2 < 0x10000ULL) continue;
                            auto it = std::lower_bound(mids.begin(), mids.end(), p2,
                                [](const MidRef &mr, uint64_t val) { return mr.addr < val; });
                            while (it != mids.end() && it->addr <= p2 + max_offset && hits.size() < kMaxRawHits) {
                                PtrChainHit h;
                                h.module_name = seg.mod_name;
                                h.base_offset = (pos + off) - seg.mod_base;
                                h.offsets.push_back(it->addr - p2);
                                h.offsets.push_back(it->off_to_target);
                                h.resolved_addr = utarget;
                                hits.push_back(std::move(h));
                                ++it;
                            }
                        }
                    }
                    pos += len;
                }
            }
        }
    }

    auto sum_off = [](const PtrChainHit &h) {
        uint64_t s = 0;
        for (uint64_t o : h.offsets) s += o;
        return s;
    };
    std::sort(hits.begin(), hits.end(), [&](const PtrChainHit &a, const PtrChainHit &b) {
        if (a.offsets.size() != b.offsets.size()) return a.offsets.size() < b.offsets.size();
        uint64_t sa = sum_off(a), sb = sum_off(b);
        if (sa != sb) return sa < sb;
        if (a.module_name != b.module_name) return a.module_name < b.module_name;
        return a.base_offset < b.base_offset;
    });

    std::vector<PtrChainHit> dedup;
    dedup.reserve(std::min<size_t>(hits.size(), 200));
    std::set<std::string> seen;
    for (auto &h : hits) {
        std::ostringstream key;
        key << h.module_name << '+' << std::hex << h.base_offset;
        for (uint64_t o : h.offsets) key << ',' << std::hex << o;
        if (seen.insert(key.str()).second) {
            dedup.push_back(std::move(h));
            if (dedup.size() >= 200) break;
        }
    }

    save_ptr_chains_file(save_path, dedup);
    return dedup;
}

std::vector<PtrChainHit> FreezerEngine::ptr_rescan(uint64_t new_target_addr, const std::string &save_path,
                                                   std::string &err_out) {
    std::vector<PtrChainHit> kept;
    if (!backend_.is_target_alive()) {
        err_out = "target process not alive";
        return kept;
    }
    uint64_t utarget = untag_addr(new_target_addr);
    std::ifstream ifs(save_path);
    if (!ifs.is_open()) {
        err_out = "no saved ptr scan file; run PTR_SCAN first";
        return kept;
    }

    bool is64 = MemBackend::is_process_64bit(backend_.target_pid());
    size_t ptr_sz = is64 ? 8 : 4;
    std::map<std::string, uint64_t> base_cache;

    std::string line;
    while (std::getline(ifs, line)) {
        if (line.empty()) continue;
        std::istringstream iss(line);
        std::string mod, base_s, offs_s;
        if (!std::getline(iss, mod, '\t') ||
            !std::getline(iss, base_s, '\t') ||
            !std::getline(iss, offs_s, '\t')) {
            continue;
        }
        uint64_t base_off = std::strtoull(base_s.c_str(), nullptr, 16);
        std::vector<uint64_t> offsets;
        std::stringstream oss(offs_s);
        std::string tok;
        while (std::getline(oss, tok, ',')) {
            if (!tok.empty()) offsets.push_back(std::strtoull(tok.c_str(), nullptr, 16));
        }
        if (offsets.empty()) continue;

        auto bit = base_cache.find(mod);
        uint64_t mod_base = 0;
        if (bit == base_cache.end()) {
            mod_base = backend_.get_module_base(mod);
            base_cache[mod] = mod_base;
        } else {
            mod_base = bit->second;
        }
        if (mod_base == 0) continue;

        uint64_t cur = mod_base + base_off;
        bool ok = true;
        for (uint64_t off : offsets) {
            uint8_t pbuf[8]{};
            if (backend_.read_mem(cur, pbuf, ptr_sz) != static_cast<ssize_t>(ptr_sz)) {
                ok = false;
                break;
            }
            uint64_t ptr = read_ptr_from_buf(pbuf, is64);
            if (ptr < 0x10000ULL) {
                ok = false;
                break;
            }
            cur = ptr + off;
        }
        if (ok && untag_addr(cur) == utarget) {
            PtrChainHit h;
            h.module_name = mod;
            h.base_offset = base_off;
            h.offsets = std::move(offsets);
            h.resolved_addr = utarget;
            kept.push_back(std::move(h));
        }
    }

    save_ptr_chains_file(save_path, kept);
    return kept;
}

} // namespace kmem
