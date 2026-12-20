#include "table_parser.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

namespace kmem {

namespace {

std::string trim_s(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string strip_quotes(std::string s) {
    s = trim_s(s);
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        s = s.substr(1, s.size() - 2);
    }
    return s;
}

std::string xml_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out.push_back(c);
    }
    return out;
}

std::string xml_unescape(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '&') {
            if (s.compare(i, 5, "&amp;") == 0) { out.push_back('&'); i += 4; continue; }
            if (s.compare(i, 4, "&lt;") == 0) { out.push_back('<'); i += 3; continue; }
            if (s.compare(i, 4, "&gt;") == 0) { out.push_back('>'); i += 3; continue; }
            if (s.compare(i, 6, "&quot;") == 0) { out.push_back('"'); i += 5; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

const char *ct_type_name(ValueType t) {
    switch (t) {
        case ValueType::I8:  return "Byte";
        case ValueType::I16: return "2 Bytes";
        case ValueType::I32: return "4 Bytes";
        case ValueType::F32: return "Float";
        case ValueType::I64: return "8 Bytes";
        case ValueType::F64: return "Double";
    }
    return "4 Bytes";
}

bool parse_ct_type(const std::string &s, ValueType &out) {
    std::string low;
    for (unsigned char c : trim_s(s)) low.push_back(static_cast<char>(std::tolower(c)));
    if (low == "byte") { out = ValueType::I8; return true; }
    if (low == "2 bytes") { out = ValueType::I16; return true; }
    if (low == "4 bytes") { out = ValueType::I32; return true; }
    if (low == "float") { out = ValueType::F32; return true; }
    if (low == "8 bytes") { out = ValueType::I64; return true; }
    if (low == "double") { out = ValueType::F64; return true; }
    return parse_value_type(s, out);
}

bool extract_tag(const std::string &xml, const std::string &tag, std::string &val_out, size_t start_pos = 0) {
    std::string open = "<" + tag + ">";
    std::string close = "</" + tag + ">";
    size_t p1 = xml.find(open, start_pos);
    if (p1 == std::string::npos) return false;
    p1 += open.size();
    size_t p2 = xml.find(close, p1);
    if (p2 == std::string::npos) return false;
    val_out = xml.substr(p1, p2 - p1);
    return true;
}

bool resolve_address_expr(const MemBackend &backend, const std::string &expr,
                          const std::vector<int64_t> &offsets, uint64_t &addr_out) {
    std::string s = strip_quotes(expr);
    if (s.empty()) return false;

    uint64_t cur = 0;
    size_t plus = s.find('+');
    if (plus != std::string::npos) {
        std::string mod = trim_s(s.substr(0, plus));
        std::string off_s = trim_s(s.substr(plus + 1));
        uint64_t base = backend.get_module_base(mod);
        if (base == 0) return false;
        uint64_t off = std::strtoull(off_s.c_str(), nullptr, 16);
        cur = base + off;
    } else {
        cur = std::strtoull(s.c_str(), nullptr, 16);
        if (cur == 0) return false;
    }

    if (!offsets.empty()) {
        // Cheat Engine stores offsets bottom-up (last element dereferenced first on base).
        for (size_t i = offsets.size(); i-- > 0;) {
            uint64_t next_ptr = 0;
            if (backend.read_mem(cur, &next_ptr, sizeof(next_ptr)) != static_cast<ssize_t>(sizeof(next_ptr))) {
                return false;
            }
            next_ptr = untag_addr(next_ptr);
            if (next_ptr < 0x10000ULL) return false;
            cur = static_cast<uint64_t>(static_cast<int64_t>(next_ptr) + offsets[i]);
        }
    }

    addr_out = untag_addr(cur);
    return addr_out != 0;
}

bool write_uid_speed(const std::string &cmd) {
    FILE *f = std::fopen("/proc/uid_speed", "w");
    if (!f) return false;
    std::fprintf(f, "%s\n", cmd.c_str());
    std::fclose(f);
    return true;
}

} // namespace

bool TableParser::export_ct(const std::string &path, const std::vector<SavedItem> &items, std::string &err_out) {
    FILE *f = std::fopen(path.c_str(), "w");
    if (!f) {
        err_out = "cannot open file for write: " + path;
        return false;
    }
    std::fprintf(f, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n");
    std::fprintf(f, "<CheatTable CheatEngineTableVersion=\"42\">\n");
    std::fprintf(f, "  <CheatEntries>\n");
    for (const auto &it : items) {
        std::fprintf(f, "    <CheatEntry>\n");
        std::fprintf(f, "      <ID>%d</ID>\n", it.id);
        std::fprintf(f, "      <Description>\"%s\"</Description>\n", xml_escape(it.name).c_str());
        std::fprintf(f, "      <VariableType>%s</VariableType>\n", ct_type_name(it.type));
        std::fprintf(f, "      <Address>%llX</Address>\n", static_cast<unsigned long long>(untag_addr(it.addr)));
        std::fprintf(f, "    </CheatEntry>\n");
    }
    std::fprintf(f, "  </CheatEntries>\n");
    std::fprintf(f, "</CheatTable>\n");
    std::fclose(f);
    return true;
}

CtImportSummary TableParser::import_ct(const std::string &path, MemBackend &backend, FreezerEngine &freezer, std::string &err_out) {
    CtImportSummary sum;
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        err_out = "cannot open file: " + path;
        return sum;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    std::string xml = oss.str();

    size_t pos = 0;
    while (true) {
        size_t e_start = xml.find("<CheatEntry>", pos);
        if (e_start == std::string::npos) break;
        size_t e_end = xml.find("</CheatEntry>", e_start);
        if (e_end == std::string::npos) break;

        // Handle flat leaf entries cleanly (skip nested container tags by checking before next <CheatEntry>)
        size_t inner_next = xml.find("<CheatEntry>", e_start + 12);
        if (inner_next != std::string::npos && inner_next < e_end) {
            pos = inner_next;
            continue;
        }

        std::string block = xml.substr(e_start, e_end - e_start + 13);
        pos = e_end + 13;

        if (block.find("<AssemblerScript>") != std::string::npos) {
            ++sum.skipped_scripts;
            continue;
        }

        std::string var_type_str, addr_str;
        if (!extract_tag(block, "VariableType", var_type_str) ||
            !extract_tag(block, "Address", addr_str)) {
            continue;
        }
        ValueType vt = ValueType::I32;
        if (!parse_ct_type(var_type_str, vt)) continue;

        std::string desc = "CT_Entry";
        if (extract_tag(block, "Description", desc)) {
            desc = strip_quotes(xml_unescape(desc));
        }

        std::vector<int64_t> offsets;
        std::string off_block;
        if (extract_tag(block, "Offsets", off_block)) {
            size_t op = 0;
            std::string one;
            while (extract_tag(off_block, "Offset", one, op)) {
                op = off_block.find("</Offset>", op) + 9;
                int64_t ov = std::strtoll(trim_s(one).c_str(), nullptr, 16);
                offsets.push_back(ov);
            }
        }

        uint64_t resolved = 0;
        if (!resolve_address_expr(backend, addr_str, offsets, resolved)) {
            ++sum.unresolved;
            continue;
        }

        uint64_t raw = 0;
        backend.read_mem(resolved, &raw, value_type_size(vt));
        freezer.add_item(resolved, vt, desc, format_value_bytes(vt, raw), false);
        ++sum.imported;
    }
    return sum;
}

bool TableParser::run_macro_file(const std::string &path, MemBackend &backend, ScannerEngine &scanner,
                                 FreezerEngine &freezer, std::vector<std::string> &logs_out) {
    logs_out.clear();
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        logs_out.push_back("ERR cannot open macro: " + path);
        return false;
    }
    if (!backend.is_target_alive()) {
        logs_out.push_back("ERR target not attached");
        return false;
    }

    std::string line;
    int lineno = 0;
    while (std::getline(ifs, line)) {
        ++lineno;
        std::string s = trim_s(line);
        if (s.empty() || s[0] == '#') continue;

        std::istringstream iss(s);
        std::string op;
        iss >> op;
        for (char &c : op) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        std::string err;
        if (op == "search") {
            std::string t_s, v_s, r_s = "A,Ca,Cd,Cb";
            iss >> t_s >> v_s >> r_s;
            ValueType vt = ValueType::I32;
            if (!parse_value_type(t_s, vt) || !scanner.search_exact(vt, v_s, parse_region_mask(r_s), err)) {
                logs_out.push_back("L" + std::to_string(lineno) + " ERR " + err);
                return false;
            }
            logs_out.push_back("L" + std::to_string(lineno) + " search -> " + std::to_string(scanner.result_count()));
        } else if (op == "refine") {
            std::string t_s, v_s;
            iss >> t_s >> v_s;
            ValueType vt = ValueType::I32;
            if (!parse_value_type(t_s, vt) || !scanner.refine_exact(vt, v_s, err)) {
                logs_out.push_back("L" + std::to_string(lineno) + " ERR " + err);
                return false;
            }
            logs_out.push_back("L" + std::to_string(lineno) + " refine -> " + std::to_string(scanner.result_count()));
        } else if (op == "group") {
            std::string g_s, r_s = "A,Ca,Cd,Cb";
            iss >> g_s >> r_s;
            if (!scanner.search_group(g_s, parse_region_mask(r_s), err)) {
                logs_out.push_back("L" + std::to_string(lineno) + " ERR " + err);
                return false;
            }
            logs_out.push_back("L" + std::to_string(lineno) + " group -> " + std::to_string(scanner.result_count()));
        } else if (op == "write_all") {
            std::string v_s;
            iss >> v_s;
            size_t n = scanner.write_all(v_s);
            logs_out.push_back("L" + std::to_string(lineno) + " write_all -> " + std::to_string(n));
        } else if (op == "save") {
            std::string name, val;
            int limit = 10;
            iss >> name >> limit;
            auto slice = scanner.get_results_slice(0, static_cast<size_t>(std::max(1, limit)));
            int added = 0;
            for (const auto &e : slice) {
                freezer.add_item(e.addr, e.type, name, format_value_bytes(e.type, e.raw_val), false);
                ++added;
            }
            logs_out.push_back("L" + std::to_string(lineno) + " saved -> " + std::to_string(added));
        } else if (op == "freeze") {
            int on = 1;
            iss >> on;
            freezer.set_all_frozen(on != 0);
            logs_out.push_back("L" + std::to_string(lineno) + " freeze=" + std::to_string(on != 0));
        } else if (op == "sleep_ms") {
            int ms = 100;
            iss >> ms;
            std::this_thread::sleep_for(std::chrono::milliseconds(std::max(1, std::min(10000, ms))));
        } else if (op == "speed") {
            std::string scale;
            iss >> scale;
            write_uid_speed("scale " + scale);
            logs_out.push_back("L" + std::to_string(lineno) + " speed " + scale);
        } else if (op == "jump") {
            std::string ms;
            iss >> ms;
            write_uid_speed("jump " + ms);
            logs_out.push_back("L" + std::to_string(lineno) + " jump " + ms);
        } else {
            logs_out.push_back("L" + std::to_string(lineno) + " SKIP unknown: " + op);
        }
    }
    return true;
}

} // namespace kmem
