#include "../ceserver/ce_server.h"
#include "../common/mem_backend.h"
#include "../engine/freezer.h"
#include "../engine/scanner.h"
#include "../script/table_parser.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

std::vector<std::string> split_ws(const std::string &line) {
    std::vector<std::string> out;
    std::istringstream iss(line);
    std::string tok;
    while (iss >> tok) out.push_back(std::move(tok));
    return out;
}

bool parse_hex_u64(const std::string &s, uint64_t &out) {
    if (s.empty()) return false;
    errno = 0;
    char *endp = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &endp, 16);
    if (errno != 0 || endp == s.c_str() || *endp != '\0') return false;
    out = static_cast<uint64_t>(v);
    return true;
}

std::string upper_copy(std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string sanitize_field(std::string s) {
    for (char &c : s) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return s;
}

bool parse_fuzzy_op(const std::string &s, kmem::FuzzyOp &out) {
    std::string u = upper_copy(s);
    if (u == "INC" || u == "+") { out = kmem::FuzzyOp::INC; return true; }
    if (u == "DEC" || u == "-") { out = kmem::FuzzyOp::DEC; return true; }
    if (u == "UNCHANGED" || u == "EQ" || u == "=") { out = kmem::FuzzyOp::UNCHANGED; return true; }
    if (u == "CHANGED" || u == "NE" || u == "!") { out = kmem::FuzzyOp::CHANGED; return true; }
    return false;
}

std::vector<size_t> parse_index_csv(const std::string &s) {
    std::vector<size_t> out;
    std::stringstream ss(s);
    std::string tok;
    while (std::getline(ss, tok, ',')) {
        if (!tok.empty()) out.push_back(static_cast<size_t>(std::strtoull(tok.c_str(), nullptr, 10)));
    }
    return out;
}

void print_hex_dump(uint64_t base, const uint8_t *buf, size_t n) {
    for (size_t off = 0; off < n; off += 16) {
        size_t row = std::min<size_t>(16, n - off);
        std::printf("%012llx:", static_cast<unsigned long long>(base + off));
        for (size_t i = 0; i < 16; ++i) {
            if (i < row) std::printf(" %02x", buf[off + i]);
            else std::printf("   ");
        }
        std::printf("  ");
        for (size_t i = 0; i < row; ++i) {
            unsigned char c = buf[off + i];
            std::printf("%c", (c >= 32 && c < 127) ? static_cast<char>(c) : '.');
        }
        std::printf("\n");
    }
}

void handle_core_cmd(const std::vector<std::string> &args, const std::string &cmd, bool pipe_mode,
                     kmem::MemBackend &backend, kmem::ScannerEngine &scanner, kmem::FreezerEngine &freezer) {
    if (cmd == "PING") {
        auto info = backend.driver_info();
        std::printf("OK PONG pid=%d alive=%d count=%zu fuzzy=%d drv=%d brps=%u wrps=%u\n",
                    backend.target_pid(),
                    backend.is_target_alive() ? 1 : 0,
                    scanner.result_count(),
                    scanner.has_fuzzy_chunks() ? 1 : 0,
                    backend.has_kernel_driver() ? 1 : 0,
                    info.num_brps,
                    info.num_wrps);
    } else if (cmd == "DRVINFO") {
        auto info = backend.driver_info();
        std::printf("OK DRV available=%d active=%d version=0x%x brps=%u wrps=%u step_fix=%d slots=%u\n",
                    info.available ? 1 : 0,
                    backend.has_kernel_driver() ? 1 : 0,
                    info.version,
                    info.num_brps,
                    info.num_wrps,
                    info.has_step_fix ? 1 : 0,
                    info.active_slots);
    } else if (cmd == "WP_ADD") {
        uint64_t addr = 0;
        if (args.size() < 2 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: WP_ADD <hex_addr> [write|read|rw|exec] [size=4] [slot=0] [tid=-1]\n");
            return;
        }
        if (backend.target_pid() <= 0) {
            std::printf("ERR not attached\n");
            return;
        }
        uint32_t bptype = KMEM_WP_WRITE;
        if (args.size() >= 3) {
            std::string bt = upper_copy(args[2]);
            if (bt == "READ" || bt == "R") bptype = KMEM_WP_READ;
            else if (bt == "RW" || bt == "ACCESS") bptype = KMEM_WP_RW;
            else if (bt == "EXEC" || bt == "X") bptype = KMEM_WP_EXEC;
        }
        uint32_t bpsize = (args.size() >= 4) ? static_cast<uint32_t>(std::strtoul(args[3].c_str(), nullptr, 0)) : 4u;
        uint32_t slot = (args.size() >= 5) ? static_cast<uint32_t>(std::strtoul(args[4].c_str(), nullptr, 0)) : 0u;
        int tid = (args.size() >= 6) ? std::atoi(args[5].c_str()) : -1;
        uint32_t attached = 0;
        int err = 0;
        if (backend.wp_add(backend.target_pid(), tid, slot, bptype, bpsize, addr, &attached, &err)) {
            std::printf("OK WP_ADD slot=%u threads=%u\n", slot, attached);
        } else {
            std::printf("ERR WP_ADD errno=%d (%s)\n", err, std::strerror(err));
        }
    } else if (cmd == "WP_DEL") {
        uint32_t slot = (args.size() >= 2) ? static_cast<uint32_t>(std::strtoul(args[1].c_str(), nullptr, 0)) : 0u;
        std::printf("%s\n", backend.wp_del(slot) ? "OK WP_DEL" : "ERR WP_DEL");
    } else if (cmd == "WP_CLEAR") {
        std::printf("%s\n", backend.wp_clear() ? "OK WP_CLEAR" : "ERR WP_CLEAR");
    } else if (cmd == "WP_POLL") {
        uint32_t timeout = (args.size() >= 2) ? static_cast<uint32_t>(std::strtoul(args[1].c_str(), nullptr, 0)) : 500u;
        uint32_t max_ev = (args.size() >= 3) ? static_cast<uint32_t>(std::strtoul(args[2].c_str(), nullptr, 0)) : 32u;
        std::vector<kmem_wp_event> evts;
        uint32_t dropped = 0;
        int n = backend.wp_poll(timeout, evts, max_ev, &dropped);
        if (n < 0) {
            std::printf("ERR WP_POLL errno=%d (%s)\n", -n, std::strerror(-n));
        } else {
            std::printf("OK WP_POLL %d dropped=%u\n", n, dropped);
            for (const auto &e : evts) {
                std::printf("tid=%u slot=%u pc=0x%012llx sp=0x%012llx hit=0x%012llx watched=0x%012llx x0=0x%llx\n",
                            e.tid, e.slot,
                            static_cast<unsigned long long>(e.pc),
                            static_cast<unsigned long long>(e.sp),
                            static_cast<unsigned long long>(e.hit_addr),
                            static_cast<unsigned long long>(e.watched_addr),
                            static_cast<unsigned long long>(e.regs[0]));
            }
        }
    } else if (cmd == "PS") {
        bool all = (args.size() >= 2 && upper_copy(args[1]) == "ALL");
        auto list = backend.list_processes(!all);
        std::printf("OK COUNT %zu\n", list.size());
        for (const auto &p : list) {
            std::printf("%d\t%d\t%s\n", p.pid, p.uid, sanitize_field(p.name).c_str());
        }
    } else if (cmd == "ATTACH") {
        if (args.size() < 2) {
            std::printf("ERR missing pid\n");
        } else {
            int pid = std::atoi(args[1].c_str());
            if (backend.attach(pid)) {
                scanner.clear();
                freezer.clear();
                auto maps = backend.get_maps(true);
                std::printf("OK ATTACHED pid=%d rw_regions=%zu\n", pid, maps.size());
            } else {
                std::printf("ERR attach failed pid=%d\n", pid);
            }
        }
    } else if (cmd == "MAPS") {
        bool rw_only = (args.size() >= 2 && upper_copy(args[1]) == "RW");
        auto maps = backend.get_maps(rw_only);
        std::printf("OK MAPS %zu\n", maps.size());
        size_t limit = pipe_mode ? std::min<size_t>(maps.size(), 512) : maps.size();
        for (size_t i = 0; i < limit; ++i) {
            const auto &m = maps[i];
            std::printf("%012llx-%012llx %c%c%c%c %s %s\n",
                        static_cast<unsigned long long>(m.start),
                        static_cast<unsigned long long>(m.end),
                        m.r ? 'r' : '-',
                        m.w ? 'w' : '-',
                        m.x ? 'x' : '-',
                        m.is_private ? 'p' : 's',
                        kmem::region_tag_name(m.tag),
                        m.path.empty() ? "[anon]" : m.path.c_str());
        }
    } else if (cmd == "MODBASE") {
        if (args.size() < 2) {
            std::printf("ERR missing so_name\n");
        } else {
            uint64_t base = backend.get_module_base(args[1]);
            if (base != 0) std::printf("OK %012llx\n", static_cast<unsigned long long>(base));
            else std::printf("ERR module not found\n");
        }
    } else if (cmd == "READ") {
        uint64_t addr = 0;
        if (args.size() < 3 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: READ <hex_addr> <len>\n");
        } else {
            size_t len = static_cast<size_t>(std::strtoull(args[2].c_str(), nullptr, 0));
            if (len == 0 || len > kmem::KMEM_MAX_CHUNK) {
                std::printf("ERR invalid len\n");
            } else {
                std::vector<uint8_t> buf(len);
                ssize_t n = backend.read_mem(addr, buf.data(), len);
                if (n < 0) {
                    std::printf("ERR read errno=%d (%s)\n", static_cast<int>(-n), std::strerror(static_cast<int>(-n)));
                } else {
                    std::printf("OK READ %zd HEX ", n);
                    for (ssize_t i = 0; i < n; ++i) std::printf("%02x", buf[static_cast<size_t>(i)]);
                    if (n == 4) {
                        int32_t d = 0; float f = 0.0f;
                        std::memcpy(&d, buf.data(), 4);
                        std::memcpy(&f, buf.data(), 4);
                        std::printf(" I32=%d F32=%.6g", d, static_cast<double>(f));
                    } else if (n == 8) {
                        int64_t q = 0; double e = 0.0;
                        std::memcpy(&q, buf.data(), 8);
                        std::memcpy(&e, buf.data(), 8);
                        std::printf(" I64=%lld F64=%.10g", static_cast<long long>(q), e);
                    }
                    std::printf("\n");
                }
            }
        }
    } else if (cmd == "WRITE") {
        uint64_t addr = 0, raw = 0;
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 4 || !parse_hex_u64(args[1], addr) ||
            !kmem::parse_value_type(args[2], vt) || !kmem::parse_value_bytes(vt, args[3], raw)) {
            std::printf("ERR usage: WRITE <hex_addr> <B|W|D|F|Q|E> <val>\n");
        } else {
            size_t sz = kmem::value_type_size(vt);
            uint64_t old_raw = 0;
            bool had_old = (backend.read_mem(addr, &old_raw, sz) == static_cast<ssize_t>(sz));
            ssize_t n = backend.write_mem(addr, &raw, sz);
            if (n < 0) {
                std::printf("ERR write errno=%d (%s)\n", static_cast<int>(-n), std::strerror(static_cast<int>(-n)));
            } else {
                if (had_old) scanner.push_write_undo({{addr, vt, old_raw}}, "WRITE");
                std::printf("OK WROTE %zd bytes\n", n);
            }
        }
    } else if (cmd == "HEXDUMP") {
        uint64_t addr = 0;
        if (args.size() < 3 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: HEXDUMP <hex_addr> <len>\n");
        } else {
            size_t len = static_cast<size_t>(std::strtoull(args[2].c_str(), nullptr, 0));
            if (len == 0 || len > 4096) len = 128;
            std::vector<uint8_t> buf(len);
            ssize_t n = backend.read_mem(addr, buf.data(), len);
            if (n < 0) std::printf("ERR read errno=%d (%s)\n", static_cast<int>(-n), std::strerror(static_cast<int>(-n)));
            else {
                std::printf("OK HEXDUMP %zd\n", n);
                print_hex_dump(addr, buf.data(), static_cast<size_t>(n));
            }
        }
    }
}

void handle_scan_cmd(const std::vector<std::string> &args, const std::string &cmd,
                     kmem::ScannerEngine &scanner) {
    std::string err;
    if (cmd == "SEARCH") {
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 3 || !kmem::parse_value_type(args[1], vt)) {
            std::printf("ERR usage: SEARCH <type> <expr> [regions]\n");
            return;
        }
        uint32_t mask = (args.size() >= 4) ? kmem::parse_region_mask(args[3]) : kmem::REG_DEFAULT;
        if (scanner.search_exact(vt, args[2], mask, err)) {
            auto st = scanner.last_stats();
            std::printf("OK COUNT %zu ms=%.1f pages=%zu skipped=%zu\n",
                        scanner.result_count(), st.elapsed_ms, st.total_pages, st.skipped_pages);
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "REFINE") {
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 3 || !kmem::parse_value_type(args[1], vt)) {
            std::printf("ERR usage: REFINE <type> <expr>\n");
            return;
        }
        if (scanner.refine_exact(vt, args[2], err)) {
            std::printf("OK COUNT %zu\n", scanner.result_count());
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "FUZZY_INIT") {
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 2 || !kmem::parse_value_type(args[1], vt)) {
            std::printf("ERR usage: FUZZY_INIT <type> [regions]\n");
            return;
        }
        uint32_t mask = (args.size() >= 3) ? kmem::parse_region_mask(args[2]) : kmem::REG_DEFAULT;
        if (scanner.fuzzy_init(vt, mask, err)) {
            auto st = scanner.last_stats();
            std::printf("OK FUZZY %zu ms=%.1f pages=%zu skipped=%zu\n",
                        scanner.result_count(), st.elapsed_ms, st.total_pages, st.skipped_pages);
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "FUZZY") {
        kmem::FuzzyOp op = kmem::FuzzyOp::INC;
        if (args.size() < 2 || !parse_fuzzy_op(args[1], op)) {
            std::printf("ERR usage: FUZZY <INC|DEC|UNCHANGED|CHANGED>\n");
            return;
        }
        if (scanner.fuzzy_refine(op, err)) {
            std::printf("OK COUNT %zu fuzzy=%d\n", scanner.result_count(), scanner.has_fuzzy_chunks() ? 1 : 0);
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "ENC_INIT") {
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 3 || !kmem::parse_value_type(args[1], vt)) {
            std::printf("ERR usage: ENC_INIT <type> <val> [regions]\n");
            return;
        }
        uint32_t mask = (args.size() >= 4) ? kmem::parse_region_mask(args[3]) : kmem::REG_DEFAULT;
        if (scanner.enc_init(vt, args[2], mask, err)) {
            auto st = scanner.last_stats();
            std::printf("OK ENC_INIT %zu ms=%.1f pages=%zu skipped=%zu\n",
                        scanner.result_count(), st.elapsed_ms, st.total_pages, st.skipped_pages);
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "ENC_REFINE") {
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 3 || !kmem::parse_value_type(args[1], vt)) {
            std::printf("ERR usage: ENC_REFINE <type> <val>\n");
            return;
        }
        if (scanner.enc_refine(vt, args[2], err)) {
            std::printf("OK COUNT %zu enc=%d\n", scanner.result_count(), scanner.has_enc_snapshot() ? 1 : 0);
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "GROUP") {
        if (args.size() < 2) {
            std::printf("ERR usage: GROUP <expr> [regions]\n");
            return;
        }
        uint32_t mask = (args.size() >= 3) ? kmem::parse_region_mask(args[2]) : kmem::REG_DEFAULT;
        if (scanner.search_group(args[1], mask, err)) {
            std::printf("OK COUNT %zu\n", scanner.result_count());
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "FILTER_STABLE") {
        int samples = (args.size() >= 2) ? std::atoi(args[1].c_str()) : 3;
        int interval = (args.size() >= 3) ? std::atoi(args[2].c_str()) : 350;
        size_t kept = scanner.filter_stable(samples, interval);
        std::printf("OK COUNT %zu\n", kept);
    } else if (cmd == "BISECT_TEST") {
        size_t mod = scanner.bisect_apply_plus1(err);
        if (!err.empty()) std::printf("ERR %s\n", err.c_str());
        else std::printf("OK BISECT_TEST modified=%zu total=%zu\n", mod, scanner.result_count());
    } else if (cmd == "BISECT_REVERT") {
        size_t rest = scanner.bisect_revert();
        std::printf("OK BISECT_REVERT restored=%zu\n", rest);
    } else if (cmd == "BISECT_KEEP") {
        if (args.size() < 2) {
            std::printf("ERR usage: BISECT_KEEP <first|second> [revert=0|1]\n");
            return;
        }
        bool first = (upper_copy(args[1]) == "FIRST" || args[1] == "1");
        bool rev = (args.size() >= 3) ? (std::atoi(args[2].c_str()) != 0) : true;
        size_t rem = scanner.bisect_keep_half(first, rev);
        std::printf("OK COUNT %zu\n", rem);
    } else if (cmd == "RESULTS") {
        size_t off = (args.size() >= 2) ? static_cast<size_t>(std::strtoull(args[1].c_str(), nullptr, 10)) : 0;
        size_t lim = (args.size() >= 3) ? static_cast<size_t>(std::strtoull(args[2].c_str(), nullptr, 10)) : 100;
        if (lim > 500) lim = 500;
        auto slice = scanner.get_results_slice(off, lim);
        std::printf("OK TOTAL %zu SHOWN %zu\n", scanner.result_count(), slice.size());
        for (size_t i = 0; i < slice.size(); ++i) {
            const auto &e = slice[i];
            uint64_t dec_raw = kmem::ScannerEngine::decode_entry_raw(e);
            std::string enc_tag = kmem::ScannerEngine::format_enc_tag(e);
            std::printf("%zu\t%012llx\t%s\t%s\t%s\t%s\t%s\n",
                        off + i,
                        static_cast<unsigned long long>(kmem::untag_addr(e.addr)),
                        kmem::value_type_code(e.type),
                        kmem::region_tag_name(e.region_tag),
                        kmem::format_value_bytes(e.type, dec_raw).c_str(),
                        enc_tag.c_str(),
                        kmem::format_value_bytes(e.type, e.raw_val).c_str());
        }
    } else if (cmd == "WRITE_LIST") {
        if (args.size() < 3) {
            std::printf("ERR usage: WRITE_LIST <idx_csv|all> <val>\n");
            return;
        }
        size_t n = 0;
        if (upper_copy(args[1]) == "ALL") n = scanner.write_all(args[2]);
        else n = scanner.write_indices(parse_index_csv(args[1]), args[2]);
        std::printf("OK WROTE %zu\n", n);
    } else if (cmd == "CLEAR") {
        scanner.clear();
        std::printf("OK CLEARED\n");
    } else if (cmd == "UNDO") {
        std::string desc;
        if (scanner.undo(desc)) {
            std::printf("OK UNDO %s count=%zu fuzzy=%d enc=%d rem=%zu\n",
                        desc.c_str(),
                        scanner.result_count(),
                        scanner.has_fuzzy_chunks() ? 1 : 0,
                        scanner.has_enc_snapshot() ? 1 : 0,
                        scanner.undo_depth());
        } else {
            std::printf("ERR %s\n", desc.c_str());
        }
    }
}

void handle_save_radar_script_cmd(const std::vector<std::string> &args, const std::string &cmd,
                                  kmem::MemBackend &backend, kmem::ScannerEngine &scanner, kmem::FreezerEngine &freezer) {
    std::string err;
    if (cmd == "SAVE_ADD") {
        uint64_t addr = 0;
        kmem::ValueType vt = kmem::ValueType::I32;
        if (args.size() < 5 || !parse_hex_u64(args[1], addr) || !kmem::parse_value_type(args[2], vt)) {
            std::printf("ERR usage: SAVE_ADD <hex_addr> <type> <name> <val> [frozen]\n");
            return;
        }
        bool frozen = (args.size() >= 6) && (std::atoi(args[5].c_str()) != 0);
        int id = freezer.add_item(addr, vt, args[3], args[4], frozen);
        std::printf("OK SAVED id=%d\n", id);
    } else if (cmd == "SAVE_RESULT") {
        if (args.size() < 2) {
            std::printf("ERR usage: SAVE_RESULT <idx> [name]\n");
            return;
        }
        size_t idx = static_cast<size_t>(std::strtoull(args[1].c_str(), nullptr, 10));
        const auto &res = scanner.results();
        if (idx >= res.size()) {
            std::printf("ERR result index out of range\n");
            return;
        }
        const auto &e = res[idx];
        std::string nm;
        if (args.size() >= 3 && !args[2].empty()) {
            nm = args[2];
        } else {
            char nbuf[32];
            std::snprintf(nbuf, sizeof(nbuf), "Var_%04llx",
                          static_cast<unsigned long long>(kmem::untag_addr(e.addr) & 0xFFFFULL));
            nm = nbuf;
        }
        std::string plain_str = kmem::format_value_bytes(e.type, kmem::ScannerEngine::decode_entry_raw(e));
        int id = freezer.add_item(e.addr, e.type, nm, plain_str, false, e.enc);
        std::printf("OK SAVED id=%d\n", id);
    } else if (cmd == "SAVE_DEL") {
        if (args.size() < 2) {
            std::printf("ERR usage: SAVE_DEL <id>\n");
            return;
        }
        int id = std::atoi(args[1].c_str());
        std::printf("%s\n", freezer.remove_item(id) ? "OK DELETED" : "ERR id not found");
    } else if (cmd == "SAVE_LIST") {
        auto list = freezer.list_items();
        std::printf("OK SAVED_LIST %zu interval=%d\n", list.size(), freezer.interval_ms());
        for (const auto &it : list) {
            std::string enc_tag = kmem::format_enc_tag(it.type, it.enc);
            std::printf("%d\t%012llx\t%s\t%s\t%s\t%s\t%d\t%s\n",
                        it.id,
                        static_cast<unsigned long long>(kmem::untag_addr(it.addr)),
                        kmem::value_type_code(it.type),
                        sanitize_field(it.name).c_str(),
                        it.val_str.c_str(),
                        it.live_val.c_str(),
                        it.frozen ? 1 : 0,
                        enc_tag.c_str());
        }
    } else if (cmd == "SAVE_SET") {
        if (args.size() < 4) {
            std::printf("ERR usage: SAVE_SET <id> <name|val|frozen> <value>\n");
            return;
        }
        int id = std::atoi(args[1].c_str());
        std::string field = upper_copy(args[2]);
        bool ok = false;
        if (field == "NAME") ok = freezer.update_item(id, &args[3], nullptr, nullptr);
        else if (field == "VAL") {
            uint64_t old_raw = 0;
            uint64_t target_addr = 0;
            kmem::ValueType target_type = kmem::ValueType::I32;
            bool had_old = false;
            auto items = freezer.list_items();
            for (const auto &it : items) {
                if (it.id == id) {
                    target_addr = it.addr;
                    target_type = it.type;
                    had_old = (backend.read_mem(it.addr, &old_raw, kmem::value_type_size(it.type)) ==
                               static_cast<ssize_t>(kmem::value_type_size(it.type)));
                    break;
                }
            }
            ok = freezer.update_item(id, nullptr, &args[3], nullptr);
            if (ok && had_old) {
                scanner.push_write_undo({{target_addr, target_type, old_raw}}, "SAVE_SET");
            }
        }
        else if (field == "FROZEN") {
            int fz = std::atoi(args[3].c_str());
            ok = freezer.update_item(id, nullptr, nullptr, &fz);
        }
        std::printf("%s\n", ok ? "OK UPDATED" : "ERR update failed");
    } else if (cmd == "SAVE_FREEZE_ALL") {
        bool fz = (args.size() >= 2 && std::atoi(args[1].c_str()) != 0);
        freezer.set_all_frozen(fz);
        std::printf("OK FREEZE_ALL %d\n", fz ? 1 : 0);
    } else if (cmd == "FREEZE_INTERVAL") {
        int ms = (args.size() >= 2) ? std::atoi(args[1].c_str()) : 100;
        freezer.set_interval_ms(ms);
        std::printf("OK INTERVAL %d\n", freezer.interval_ms());
    } else if (cmd == "RADAR_INIT") {
        uint64_t addr = 0;
        if (args.size() < 2 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: RADAR_INIT <hex_addr>\n");
            return;
        }
        if (freezer.radar_snapshot(addr, err)) std::printf("OK RADAR_INIT\n");
        else std::printf("ERR %s\n", err.c_str());
    } else if (cmd == "RADAR_DIFF") {
        auto diffs = freezer.radar_diff(err);
        if (!err.empty()) {
            std::printf("ERR %s\n", err.c_str());
            return;
        }
        std::printf("OK RADAR_DIFF %zu\n", diffs.size());
        for (const auto &d : diffs) {
            std::printf("%+d\t%012llx\t%d->%d\t%.4g->%.4g\n",
                        d.offset,
                        static_cast<unsigned long long>(d.addr),
                        d.old_i32, d.new_i32,
                        static_cast<double>(d.old_f32), static_cast<double>(d.new_f32));
        }
    } else if (cmd == "RADAR_PTRS") {
        uint64_t addr = 0;
        if (args.size() < 2 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: RADAR_PTRS <hex_addr>\n");
            return;
        }
        auto ptrs = freezer.radar_sub_pointers(addr, err);
        if (!err.empty()) {
            std::printf("ERR %s\n", err.c_str());
            return;
        }
        std::printf("OK RADAR_PTRS %zu\n", ptrs.size());
        for (const auto &p : ptrs) {
            std::printf("%+d\t%012llx\t%s\t%d,%d,%d,%d\t%.3g,%.3g,%.3g,%.3g\n",
                        p.offset_in_parent,
                        static_cast<unsigned long long>(p.ptr_addr),
                        kmem::region_tag_name(p.region_tag),
                        p.i32[0], p.i32[1], p.i32[2], p.i32[3],
                        static_cast<double>(p.f32[0]), static_cast<double>(p.f32[1]),
                        static_cast<double>(p.f32[2]), static_cast<double>(p.f32[3]));
        }
    } else if (cmd == "PTR_SCAN") {
        uint64_t addr = 0;
        if (args.size() < 2 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: PTR_SCAN <hex_addr> [max_off=4096] [depth=2]\n");
            return;
        }
        uint64_t max_off = (args.size() >= 3) ? static_cast<uint64_t>(std::strtoull(args[2].c_str(), nullptr, 0)) : 4096ULL;
        int depth = (args.size() >= 4) ? std::atoi(args[3].c_str()) : 2;
        auto chains = freezer.ptr_scan(addr, max_off, depth, "/data/1/tables/last_ptr.txt", err);
        if (!err.empty()) {
            std::printf("ERR %s\n", err.c_str());
            return;
        }
        std::printf("OK PTR_SCAN %zu\n", chains.size());
        size_t show = std::min<size_t>(chains.size(), 80);
        for (size_t i = 0; i < show; ++i) {
            const auto &ch = chains[i];
            std::printf("%s+0x%llx\t", ch.module_name.c_str(), static_cast<unsigned long long>(ch.base_offset));
            for (size_t j = 0; j < ch.offsets.size(); ++j) {
                if (j > 0) std::printf(" -> ");
                std::printf("+0x%llx", static_cast<unsigned long long>(ch.offsets[j]));
            }
            std::printf("\n");
        }
    } else if (cmd == "PTR_RESCAN") {
        uint64_t addr = 0;
        if (args.size() < 2 || !parse_hex_u64(args[1], addr)) {
            std::printf("ERR usage: PTR_RESCAN <hex_addr>\n");
            return;
        }
        auto chains = freezer.ptr_rescan(addr, "/data/1/tables/last_ptr.txt", err);
        if (!err.empty()) {
            std::printf("ERR %s\n", err.c_str());
            return;
        }
        std::printf("OK PTR_RESCAN %zu\n", chains.size());
        size_t show = std::min<size_t>(chains.size(), 80);
        for (size_t i = 0; i < show; ++i) {
            const auto &ch = chains[i];
            std::printf("%s+0x%llx\t", ch.module_name.c_str(), static_cast<unsigned long long>(ch.base_offset));
            for (size_t j = 0; j < ch.offsets.size(); ++j) {
                if (j > 0) std::printf(" -> ");
                std::printf("+0x%llx", static_cast<unsigned long long>(ch.offsets[j]));
            }
            std::printf("\n");
        }
    } else if (cmd == "CT_EXPORT") {
        if (args.size() < 2) {
            std::printf("ERR usage: CT_EXPORT <path>\n");
            return;
        }
        if (kmem::TableParser::export_ct(args[1], freezer.list_items(), err)) {
            std::printf("OK CT_EXPORT %s\n", args[1].c_str());
        } else {
            std::printf("ERR %s\n", err.c_str());
        }
    } else if (cmd == "CT_IMPORT") {
        if (args.size() < 2) {
            std::printf("ERR usage: CT_IMPORT <path>\n");
            return;
        }
        auto sum = kmem::TableParser::import_ct(args[1], backend, freezer, err);
        if (!err.empty()) std::printf("ERR %s\n", err.c_str());
        else std::printf("OK CT_IMPORT imported=%d skipped_scripts=%d unresolved=%d\n",
                         sum.imported, sum.skipped_scripts, sum.unresolved);
    } else if (cmd == "RUN_SCRIPT") {
        if (args.size() < 2) {
            std::printf("ERR usage: RUN_SCRIPT <path>\n");
            return;
        }
        std::vector<std::string> logs;
        bool ok = kmem::TableParser::run_macro_file(args[1], backend, scanner, freezer, logs);
        std::printf("%s %zu\n", ok ? "OK SCRIPT" : "ERR SCRIPT", logs.size());
        for (const auto &l : logs) std::printf("%s\n", l.c_str());
    } else {
        std::printf("ERR unknown command: %s\n", cmd.c_str());
    }
}

void print_help() {
    std::printf(
        "Core:   PING | DRVINFO | PS [all] | ATTACH <pid> | MAPS [all|rw] | MODBASE <so>\n"
        "        READ <hex> <len> | WRITE <hex> <B|W|D|F|Q|E> <val> | HEXDUMP <hex> <len>\n"
        "        WP_ADD <hex> [write|read|rw|exec] [sz] [slot] [tid] | WP_DEL <slot> | WP_CLEAR | WP_POLL [ms]\n"
        "Scan:   SEARCH <t> <v> [regs] | REFINE <t> <v> | FUZZY_INIT <t> [regs]\n"
        "        FUZZY <INC|DEC|UNCHANGED|CHANGED> | ENC_INIT <t> <v> [regs] | ENC_REFINE <t> <v>\n"
        "        GROUP <expr> [regs] | FILTER_STABLE\n"
        "        BISECT_TEST | BISECT_KEEP <first|second> | BISECT_REVERT\n"
        "        RESULTS [off] [lim] | WRITE_LIST <csv|all> <v> | UNDO | CLEAR\n"
        "Save:   SAVE_ADD <hex> <t> <name> <v> [fz] | SAVE_RESULT <idx> [name] | SAVE_DEL <id> | SAVE_LIST\n"
        "        SAVE_SET <id> <name|val|frozen> <v> | SAVE_FREEZE_ALL <0|1> | FREEZE_INTERVAL <ms>\n"
        "Radar:  RADAR_INIT <hex> | RADAR_DIFF | RADAR_PTRS <hex> | PTR_SCAN <hex> [off] [depth] | PTR_RESCAN <hex>\n"
        "Table:  CT_EXPORT <path> | CT_IMPORT <path> | RUN_SCRIPT <path> | QUIT\n");
}

kmem::CeServer *g_ce_server_inst = nullptr;
void on_ce_sig(int) {
    if (g_ce_server_inst) g_ce_server_inst->request_stop();
}
} // namespace

int main(int argc, char **argv) {
    bool pipe_mode = false;
    bool ce_mode = false;
    kmem::CeServerConfig ce_cfg{};
    bool use_drv = true;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--pipe") == 0) {
            pipe_mode = true;
        } else if (std::strcmp(argv[i], "--ceserver") == 0) {
            ce_mode = true;
        } else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            ce_cfg.port = static_cast<uint16_t>(std::atoi(argv[++i]));
        } else if (std::strcmp(argv[i], "--paged-only") == 0) {
            ce_cfg.default_paged_only = true;
        } else if (std::strcmp(argv[i], "--no-paged-only") == 0) {
            ce_cfg.default_paged_only = false;
        } else if (std::strcmp(argv[i], "--local-only") == 0) {
            ce_cfg.bind_all = false;
        } else if (std::strcmp(argv[i], "--verbose") == 0) {
            ce_cfg.verbose = true;
        } else if (std::strcmp(argv[i], "--no-drv") == 0) {
            use_drv = false;
        }
    }

    kmem::MemBackend backend;
    backend.set_use_kernel_driver(use_drv);

    if (ce_mode) {
        kmem::CeServer ce_srv(backend);
        g_ce_server_inst = &ce_srv;
        std::signal(SIGINT, on_ce_sig);
        std::signal(SIGTERM, on_ce_sig);
        bool ok = ce_srv.start_and_serve(ce_cfg);
        g_ce_server_inst = nullptr;
        return ok ? 0 : 1;
    }

    kmem::ScannerEngine scanner(backend);
    kmem::FreezerEngine freezer(backend);

    if (!pipe_mode) {
        std::printf("kmem_helper interactive CLI (type HELP or QUIT)\n");
    }

    std::string line;
    while (true) {
        if (!pipe_mode) {
            std::printf("kmem> ");
            std::fflush(stdout);
        }
        if (!std::getline(std::cin, line)) break;

        std::vector<std::string> args = split_ws(line);
        if (args.empty()) {
            if (pipe_mode) {
                std::printf("END\n");
                std::fflush(stdout);
            }
            continue;
        }

        std::string cmd = upper_copy(args[0]);
        if (cmd == "QUIT" || cmd == "EXIT") {
            freezer.stop();
            backend.wp_clear();
            if (pipe_mode) {
                std::printf("OK BYE\nEND\n");
                std::fflush(stdout);
            }
            break;
        } else if (cmd == "HELP" && !pipe_mode) {
            print_help();
        } else if (cmd == "PING" || cmd == "DRVINFO" || cmd == "WP_ADD" || cmd == "WP_DEL" ||
                   cmd == "WP_CLEAR" || cmd == "WP_POLL" || cmd == "PS" || cmd == "ATTACH" ||
                   cmd == "MAPS" || cmd == "MODBASE" || cmd == "READ" || cmd == "WRITE" ||
                   cmd == "HEXDUMP") {
            handle_core_cmd(args, cmd, pipe_mode, backend, scanner, freezer);
        } else if (cmd == "SEARCH" || cmd == "REFINE" || cmd == "FUZZY_INIT" || cmd == "FUZZY" ||
                   cmd == "ENC_INIT" || cmd == "ENC_REFINE" || cmd == "GROUP" ||
                   cmd == "FILTER_STABLE" || cmd == "BISECT_TEST" ||
                   cmd == "BISECT_REVERT" || cmd == "BISECT_KEEP" || cmd == "RESULTS" ||
                   cmd == "WRITE_LIST" || cmd == "UNDO" || cmd == "CLEAR") {
            handle_scan_cmd(args, cmd, scanner);
        } else {
            handle_save_radar_script_cmd(args, cmd, backend, scanner, freezer);
        }

        if (pipe_mode) {
            std::printf("END\n");
            std::fflush(stdout);
        }
    }

    freezer.stop();
    backend.wp_clear();
    return 0;
}
