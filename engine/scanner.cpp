#include "scanner.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

namespace kmem {

namespace {

struct ValueFilter {
    ValueType type = ValueType::I32;
    bool is_range = false;
    uint64_t exact_raw = 0;
    double d_lo = 0.0;
    double d_hi = 0.0;
    int64_t i_lo = 0;
    int64_t i_hi = 0;
};

struct GroupTerm {
    ValueFilter filter;
};

struct ScanWorkChunk {
    uint64_t start = 0;
    uint64_t end = 0;
    uint32_t tag = REG_OTHER;
};

unsigned choose_worker_count(size_t task_count) {
    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    unsigned n = std::min<unsigned>(6u, std::max<unsigned>(2u, hw));
    return static_cast<unsigned>(std::min<size_t>(n, task_count));
}

std::string trim_str(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

bool is_float_type(ValueType t) {
    return t == ValueType::F32 || t == ValueType::F64;
}

double raw_to_double(ValueType t, uint64_t raw) {
    switch (t) {
        case ValueType::I8: { int8_t v = 0; std::memcpy(&v, &raw, 1); return static_cast<double>(v); }
        case ValueType::I16: { int16_t v = 0; std::memcpy(&v, &raw, 2); return static_cast<double>(v); }
        case ValueType::I32: { int32_t v = 0; std::memcpy(&v, &raw, 4); return static_cast<double>(v); }
        case ValueType::I64: { int64_t v = 0; std::memcpy(&v, &raw, 8); return static_cast<double>(v); }
        case ValueType::F32: { float v = 0.0f; std::memcpy(&v, &raw, 4); return static_cast<double>(v); }
        case ValueType::F64: { double v = 0.0; std::memcpy(&v, &raw, 8); return v; }
    }
    return 0.0;
}

int64_t raw_to_i64(ValueType t, uint64_t raw) {
    switch (t) {
        case ValueType::I8: { int8_t v = 0; std::memcpy(&v, &raw, 1); return v; }
        case ValueType::I16: { int16_t v = 0; std::memcpy(&v, &raw, 2); return v; }
        case ValueType::I32: { int32_t v = 0; std::memcpy(&v, &raw, 4); return v; }
        case ValueType::I64: { int64_t v = 0; std::memcpy(&v, &raw, 8); return v; }
        default: return 0;
    }
}

inline uint64_t read_raw_from_ptr(ValueType t, const uint8_t *p) {
    uint64_t raw = 0;
    std::memcpy(&raw, p, value_type_size(t));
    return raw;
}

inline uint64_t mask_for_type(ValueType t) {
    return enc_mask_for_type(t);
}

// Detects GG-style adjacent-key XOR syntax like "100X4", "100X8", "50.5X16".
// Returns true if syntax looks like valX<off>; err_out non-empty means syntax/type invalid.
bool try_parse_xor_rel_expr(ValueType t, const std::string &expr,
                            uint64_t &target_raw_out, size_t &max_off_out, std::string &err_out) {
    std::string s = trim_str(expr);
    size_t pos = std::string::npos;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        if (s[i] == 'X' || s[i] == 'x') {
            if (i == 1 && s[0] == '0') continue; // hex prefix 0x...
            bool all_digits = true;
            for (size_t j = i + 1; j < s.size(); ++j) {
                if (!std::isdigit(static_cast<unsigned char>(s[j]))) {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                pos = i;
                break;
            }
        }
    }
    if (pos == std::string::npos) return false;

    if (t != ValueType::I32 && t != ValueType::F32 && t != ValueType::I64 && t != ValueType::F64) {
        err_out = "adjacent XOR (valX<off>) requires D/F/Q/E type";
        return true;
    }

    std::string prefix = trim_str(s.substr(0, pos));
    if (!parse_value_bytes(t, prefix, target_raw_out)) {
        err_out = "invalid value before X";
        return true;
    }
    target_raw_out &= mask_for_type(t);
    long off = std::strtol(s.substr(pos + 1).c_str(), nullptr, 10);
    if (off < 4) off = 4;
    if (off > 64) off = 64;
    off = ((off + 3) / 4) * 4;
    max_off_out = static_cast<size_t>(off);
    err_out.clear();
    return true;
}

bool parse_value_filter(ValueType t, const std::string &expr, ValueFilter &out) {
    std::string s = trim_str(expr);
    if (s.empty()) return false;
    out = ValueFilter{};
    out.type = t;

    size_t tilde = s.find('~');
    if (tilde != std::string::npos) {
        std::string a = trim_str(s.substr(0, tilde));
        std::string b = trim_str(s.substr(tilde + 1));
        uint64_t ra = 0, rb = 0;
        if (!parse_value_bytes(t, a, ra) || !parse_value_bytes(t, b, rb)) return false;
        out.is_range = true;
        if (is_float_type(t)) {
            double va = raw_to_double(t, ra);
            double vb = raw_to_double(t, rb);
            out.d_lo = std::min(va, vb);
            out.d_hi = std::max(va, vb);
        } else {
            int64_t va = raw_to_i64(t, ra);
            int64_t vb = raw_to_i64(t, rb);
            out.i_lo = std::min(va, vb);
            out.i_hi = std::max(va, vb);
        }
        return true;
    }

    if (!parse_value_bytes(t, s, out.exact_raw)) return false;
    if (is_float_type(t)) {
        double v = raw_to_double(t, out.exact_raw);
        if (!std::isfinite(v)) return false;
        double eps = (t == ValueType::F32)
                         ? std::max(1e-3, std::fabs(v) * 1e-5)
                         : std::max(1e-5, std::fabs(v) * 1e-7);
        out.is_range = true;
        out.d_lo = v - eps;
        out.d_hi = v + eps;
    }
    return true;
}

bool match_filter(const ValueFilter &f, uint64_t raw) {
    if (is_float_type(f.type)) {
        double v = raw_to_double(f.type, raw);
        if (!std::isfinite(v)) return false;
        return v >= f.d_lo && v <= f.d_hi;
    }
    if (f.is_range) {
        int64_t v = raw_to_i64(f.type, raw);
        return v >= f.i_lo && v <= f.i_hi;
    }
    return raw == f.exact_raw;
}

bool match_fuzzy_op(ValueType t, FuzzyOp op, uint64_t old_raw, uint64_t new_raw) {
    if (is_float_type(t)) {
        double ov = raw_to_double(t, old_raw);
        double nv = raw_to_double(t, new_raw);
        if (!std::isfinite(ov) || !std::isfinite(nv)) return false;
        double eps = (t == ValueType::F32) ? 1e-4 : 1e-6;
        switch (op) {
            case FuzzyOp::INC:       return nv > ov + eps;
            case FuzzyOp::DEC:       return nv < ov - eps;
            case FuzzyOp::UNCHANGED: return std::fabs(nv - ov) <= eps;
            case FuzzyOp::CHANGED:   return std::fabs(nv - ov) > eps;
        }
    } else {
        int64_t ov = raw_to_i64(t, old_raw);
        int64_t nv = raw_to_i64(t, new_raw);
        switch (op) {
            case FuzzyOp::INC:       return nv > ov;
            case FuzzyOp::DEC:       return nv < ov;
            case FuzzyOp::UNCHANGED: return nv == ov;
            case FuzzyOp::CHANGED:   return nv != ov;
        }
    }
    return false;
}

bool plus_one_raw(ValueType t, uint64_t old_raw, uint64_t &new_raw) {
    new_raw = 0;
    switch (t) {
        case ValueType::I8: {
            int8_t v = 0; std::memcpy(&v, &old_raw, 1);
            v = static_cast<int8_t>(v + 1);
            std::memcpy(&new_raw, &v, 1);
            return true;
        }
        case ValueType::I16: {
            int16_t v = 0; std::memcpy(&v, &old_raw, 2);
            v = static_cast<int16_t>(v + 1);
            std::memcpy(&new_raw, &v, 2);
            return true;
        }
        case ValueType::I32: {
            int32_t v = 0; std::memcpy(&v, &old_raw, 4);
            v = static_cast<int32_t>(v + 1);
            std::memcpy(&new_raw, &v, 4);
            return true;
        }
        case ValueType::I64: {
            int64_t v = 0; std::memcpy(&v, &old_raw, 8);
            v = static_cast<int64_t>(v + 1);
            std::memcpy(&new_raw, &v, 8);
            return true;
        }
        case ValueType::F32: {
            float v = 0.0f; std::memcpy(&v, &old_raw, 4);
            v += 1.0f;
            std::memcpy(&new_raw, &v, 4);
            return true;
        }
        case ValueType::F64: {
            double v = 0.0; std::memcpy(&v, &old_raw, 8);
            v += 1.0;
            std::memcpy(&new_raw, &v, 8);
            return true;
        }
    }
    return false;
}

size_t scan_step_for(ValueType t) {
    size_t sz = value_type_size(t);
    return std::min<size_t>(sz, 4);
}

inline bool get_bit(const std::vector<uint8_t> &bits, size_t idx) {
    return (bits[idx >> 3] & (1u << (idx & 7))) != 0;
}

inline void clear_bit(std::vector<uint8_t> &bits, size_t idx) {
    bits[idx >> 3] &= static_cast<uint8_t>(~(1u << (idx & 7)));
}

bool parse_group_expr(const std::string &expr, std::vector<GroupTerm> &terms, size_t &span, bool &ordered) {
    terms.clear();
    span = 512;
    ordered = false;

    std::string body = trim_str(expr);
    if (body.empty()) return false;

    size_t sep3 = body.rfind(":::");
    size_t sep2 = body.rfind("::");
    if (sep3 != std::string::npos) {
        ordered = true;
        long v = std::strtol(body.substr(sep3 + 3).c_str(), nullptr, 10);
        if (v < 4 || v > 4096) return false;
        span = static_cast<size_t>(v);
        body = body.substr(0, sep3);
    } else if (sep2 != std::string::npos) {
        ordered = false;
        long v = std::strtol(body.substr(sep2 + 2).c_str(), nullptr, 10);
        if (v < 4 || v > 4096) return false;
        span = static_cast<size_t>(v);
        body = body.substr(0, sep2);
    }

    std::stringstream ss(body);
    std::string tok;
    while (std::getline(ss, tok, ';')) {
        tok = trim_str(tok);
        if (tok.empty()) continue;
        ValueType vt = ValueType::I32;
        char last = static_cast<char>(std::toupper(static_cast<unsigned char>(tok.back())));
        if (tok.size() > 1 && (last == 'B' || last == 'W' || last == 'D' || last == 'F' || last == 'Q' || last == 'E')) {
            std::string code(1, last);
            if (parse_value_type(code, vt)) {
                tok.pop_back();
            }
        }
        GroupTerm gt;
        if (!parse_value_filter(vt, tok, gt.filter)) return false;
        terms.push_back(gt);
    }
    return terms.size() >= 2;
}

std::vector<ScanWorkChunk> split_spans_to_chunks(const std::vector<MemSpan> &spans, size_t max_chunk) {
    std::vector<ScanWorkChunk> chunks;
    for (const auto &sp : spans) {
        uint64_t pos = sp.start;
        while (pos < sp.end) {
            uint64_t len = std::min<uint64_t>(max_chunk, sp.end - pos);
            chunks.push_back({pos, pos + len, sp.tag});
            pos += len;
        }
    }
    return chunks;
}

void push_exact_hit(uint64_t addr, ValueType type, uint64_t raw, uint32_t tag,
                    std::vector<ScanEntry> &out, std::atomic<size_t> &total_hits) {
    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;
    ScanEntry se;
    se.addr = addr;
    se.type = type;
    se.raw_val = raw;
    se.prev_val = raw;
    se.region_tag = tag;
    out.push_back(se);
    total_hits.fetch_add(1, std::memory_order_relaxed);
}

template <typename T>
void scan_range_typed(const uint8_t *buf, size_t nbytes, uint64_t base_addr, uint32_t tag,
                      ValueType vt, const ValueFilter &flt, size_t step,
                      std::vector<ScanEntry> &out, std::atomic<size_t> &total_hits) {
    if (nbytes < sizeof(T)) return;
    const size_t limit = nbytes - sizeof(T);
    const bool is_float = std::is_same<T, float>::value || std::is_same<T, double>::value;
    if (is_float) {
        const double lo = flt.d_lo;
        const double hi = flt.d_hi;
        for (size_t off = 0; off <= limit; off += step) {
            T v{};
            std::memcpy(&v, buf + off, sizeof(T));
            double dv = static_cast<double>(v);
            if (std::isfinite(dv) && dv >= lo && dv <= hi) {
                uint64_t raw = 0;
                std::memcpy(&raw, &v, sizeof(T));
                push_exact_hit(base_addr + off, vt, raw, tag, out, total_hits);
            }
        }
    } else if (flt.is_range) {
        const int64_t lo = flt.i_lo;
        const int64_t hi = flt.i_hi;
        for (size_t off = 0; off <= limit; off += step) {
            T v{};
            std::memcpy(&v, buf + off, sizeof(T));
            int64_t iv = static_cast<int64_t>(v);
            if (iv >= lo && iv <= hi) {
                uint64_t raw = 0;
                std::memcpy(&raw, &v, sizeof(T));
                push_exact_hit(base_addr + off, vt, raw, tag, out, total_hits);
            }
        }
    } else {
        T target{};
        std::memcpy(&target, &flt.exact_raw, sizeof(T));
        for (size_t off = 0; off <= limit; off += step) {
            T v{};
            std::memcpy(&v, buf + off, sizeof(T));
            if (v == target) {
                push_exact_hit(base_addr + off, vt, flt.exact_raw, tag, out, total_hits);
            }
        }
    }
}

void scan_buffer_exact(const uint8_t *buf, size_t nbytes, uint64_t base_addr, uint32_t tag,
                       const ValueFilter &flt, std::vector<ScanEntry> &out,
                       std::atomic<size_t> &total_hits) {
    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;

#ifdef __aarch64__
    if (!flt.is_range) {
        size_t off = 0;
        if (flt.type == ValueType::I8 && nbytes >= 16) {
            uint8_t target = static_cast<uint8_t>(flt.exact_raw & 0xFFu);
            uint8x16_t vtarg = vdupq_n_u8(target);
            for (; off + 16 <= nbytes; off += 16) {
                uint8x16_t v = vld1q_u8(buf + off);
                uint8x16_t cmp = vceqq_u8(v, vtarg);
                if (vmaxvq_u8(cmp) != 0) {
                    for (size_t k = 0; k < 16; ++k) {
                        if (buf[off + k] == target) {
                            push_exact_hit(base_addr + off + k, ValueType::I8, flt.exact_raw, tag, out, total_hits);
                        }
                    }
                    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;
                }
            }
        } else if (flt.type == ValueType::I16 && nbytes >= 16) {
            uint16_t target = static_cast<uint16_t>(flt.exact_raw & 0xFFFFu);
            uint16x8_t vtarg = vdupq_n_u16(target);
            for (; off + 16 <= nbytes; off += 16) {
                uint16x8_t v = vld1q_u16(reinterpret_cast<const uint16_t *>(buf + off));
                uint16x8_t cmp = vceqq_u16(v, vtarg);
                if (vmaxvq_u16(cmp) != 0) {
                    for (size_t k = 0; k < 16; k += 2) {
                        uint16_t val = 0;
                        std::memcpy(&val, buf + off + k, 2);
                        if (val == target) {
                            push_exact_hit(base_addr + off + k, ValueType::I16, flt.exact_raw, tag, out, total_hits);
                        }
                    }
                    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;
                }
            }
        } else if (flt.type == ValueType::I32 && nbytes >= 16) {
            uint32_t target = static_cast<uint32_t>(flt.exact_raw & 0xFFFFFFFFu);
            uint32x4_t vtarg = vdupq_n_u32(target);
            for (; off + 16 <= nbytes; off += 16) {
                uint32x4_t v = vld1q_u32(reinterpret_cast<const uint32_t *>(buf + off));
                uint32x4_t cmp = vceqq_u32(v, vtarg);
                if (vmaxvq_u32(cmp) != 0) {
                    for (size_t k = 0; k < 16; k += 4) {
                        uint32_t val = 0;
                        std::memcpy(&val, buf + off + k, 4);
                        if (val == target) {
                            push_exact_hit(base_addr + off + k, ValueType::I32, flt.exact_raw, tag, out, total_hits);
                        }
                    }
                    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;
                }
            }
        } else if (flt.type == ValueType::I64 && nbytes >= 16) {
            // step=4 for I64: check both 0-aligned and 4-aligned lanes
            uint64_t target = flt.exact_raw;
            uint64x2_t vtarg = vdupq_n_u64(target);
            for (; off + 20 <= nbytes; off += 16) {
                uint64x2_t v0 = vld1q_u64(reinterpret_cast<const uint64_t *>(buf + off));
                uint64x2_t v1 = vld1q_u64(reinterpret_cast<const uint64_t *>(buf + off + 4));
                uint32x4_t c0 = vreinterpretq_u32_u64(vceqq_u64(v0, vtarg));
                uint32x4_t c1 = vreinterpretq_u32_u64(vceqq_u64(v1, vtarg));
                if (vmaxvq_u32(vorrq_u32(c0, c1)) != 0) {
                    for (size_t k = 0; k < 16; k += 4) {
                        uint64_t val = 0;
                        std::memcpy(&val, buf + off + k, 8);
                        if (val == target) {
                            push_exact_hit(base_addr + off + k, ValueType::I64, flt.exact_raw, tag, out, total_hits);
                        }
                    }
                    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;
                }
            }
        }
        if (off > 0) {
            if (off < nbytes) {
                size_t rem_off = off;
                switch (flt.type) {
                    case ValueType::I8:  scan_range_typed<int8_t>(buf + rem_off, nbytes - rem_off, base_addr + rem_off, tag, flt.type, flt, 1, out, total_hits); break;
                    case ValueType::I16: scan_range_typed<int16_t>(buf + rem_off, nbytes - rem_off, base_addr + rem_off, tag, flt.type, flt, 2, out, total_hits); break;
                    case ValueType::I32: scan_range_typed<int32_t>(buf + rem_off, nbytes - rem_off, base_addr + rem_off, tag, flt.type, flt, 4, out, total_hits); break;
                    case ValueType::I64: scan_range_typed<int64_t>(buf + rem_off, nbytes - rem_off, base_addr + rem_off, tag, flt.type, flt, 4, out, total_hits); break;
                    default: break;
                }
            }
            return;
        }
    }
#endif

    size_t step = scan_step_for(flt.type);
    switch (flt.type) {
        case ValueType::I8:  scan_range_typed<int8_t>(buf, nbytes, base_addr, tag, flt.type, flt, step, out, total_hits); break;
        case ValueType::I16: scan_range_typed<int16_t>(buf, nbytes, base_addr, tag, flt.type, flt, step, out, total_hits); break;
        case ValueType::I32: scan_range_typed<int32_t>(buf, nbytes, base_addr, tag, flt.type, flt, step, out, total_hits); break;
        case ValueType::I64: scan_range_typed<int64_t>(buf, nbytes, base_addr, tag, flt.type, flt, step, out, total_hits); break;
        case ValueType::F32: scan_range_typed<float>(buf, nbytes, base_addr, tag, flt.type, flt, step, out, total_hits); break;
        case ValueType::F64: scan_range_typed<double>(buf, nbytes, base_addr, tag, flt.type, flt, step, out, total_hits); break;
    }
}

template <typename T, FuzzyOp OP>
size_t fuzzy_refine_chunk_typed(FuzzyChunk &c, const uint8_t *cur, size_t slots, size_t step) {
    size_t kept = 0;
    const bool is_float = std::is_same<T, float>::value || std::is_same<T, double>::value;
    const double eps = std::is_same<T, float>::value ? 1e-4 : 1e-6;
    for (size_t i = 0; i < slots; ++i) {
        if (!get_bit(c.alive_bits, i)) continue;
        size_t off = i * step;
        T ov{}, nv{};
        std::memcpy(&ov, c.data.data() + off, sizeof(T));
        std::memcpy(&nv, cur + off, sizeof(T));
        bool ok = false;
        if (is_float) {
            double dov = static_cast<double>(ov);
            double dnv = static_cast<double>(nv);
            if (std::isfinite(dov) && std::isfinite(dnv)) {
                if (OP == FuzzyOp::INC) ok = (dnv > dov + eps);
                else if (OP == FuzzyOp::DEC) ok = (dnv < dov - eps);
                else if (OP == FuzzyOp::UNCHANGED) ok = (std::fabs(dnv - dov) <= eps);
                else if (OP == FuzzyOp::CHANGED) ok = (std::fabs(dnv - dov) > eps);
            }
        } else {
            if (OP == FuzzyOp::INC) ok = (nv > ov);
            else if (OP == FuzzyOp::DEC) ok = (nv < ov);
            else if (OP == FuzzyOp::UNCHANGED) ok = (nv == ov);
            else if (OP == FuzzyOp::CHANGED) ok = (nv != ov);
        }
        if (ok) {
            std::memcpy(c.data.data() + off, cur + off, sizeof(T));
            ++kept;
        } else {
            clear_bit(c.alive_bits, i);
        }
    }
    return kept;
}

template <typename T>
size_t fuzzy_dispatch_op(FuzzyChunk &c, const uint8_t *cur, size_t slots, size_t step, FuzzyOp op) {
    switch (op) {
        case FuzzyOp::INC:       return fuzzy_refine_chunk_typed<T, FuzzyOp::INC>(c, cur, slots, step);
        case FuzzyOp::DEC:       return fuzzy_refine_chunk_typed<T, FuzzyOp::DEC>(c, cur, slots, step);
        case FuzzyOp::UNCHANGED: return fuzzy_refine_chunk_typed<T, FuzzyOp::UNCHANGED>(c, cur, slots, step);
        case FuzzyOp::CHANGED:   return fuzzy_refine_chunk_typed<T, FuzzyOp::CHANGED>(c, cur, slots, step);
    }
    return 0;
}

constexpr size_t MAX_UNDO_DEPTH = 12;
constexpr size_t MAX_UNDO_SCAN_RESULTS = 200000;

} // namespace

ScannerEngine::ScannerEngine(MemBackend &backend) : backend_(backend) {}

void ScannerEngine::drop_fuzzy() {
    fuzzy_active_ = false;
    enc_active_ = false;
    enc_v1_raw_ = 0;
    fuzzy_chunks_.clear();
    std::vector<FuzzyChunk>().swap(fuzzy_chunks_);
}

void ScannerEngine::clear() {
    drop_fuzzy();
    results_.clear();
    std::vector<ScanEntry>().swap(results_);
    bisect_backup_.clear();
}

void ScannerEngine::push_undo_entry(UndoEntry &&entry) {
    if (undo_stack_.size() >= MAX_UNDO_DEPTH) {
        undo_stack_.erase(undo_stack_.begin());
    }
    undo_stack_.push_back(std::move(entry));
}

void ScannerEngine::snapshot_scan_for_undo(const std::string &label) {
    if (fuzzy_active_ || enc_active_ || results_.empty() || results_.size() > MAX_UNDO_SCAN_RESULTS) return;
    UndoEntry ue;
    ue.kind = UndoEntry::Kind::ScanList;
    ue.label = label;
    ue.type = active_type_;
    ue.scan_results = results_;
    push_undo_entry(std::move(ue));
}

void ScannerEngine::snapshot_fuzzy_for_undo(const std::string &label) {
    if (!fuzzy_active_ || fuzzy_chunks_.empty()) return;
    UndoEntry ue;
    ue.kind = UndoEntry::Kind::FuzzyBits;
    ue.label = label;
    ue.type = active_type_;
    ue.fuzzy_bits.reserve(fuzzy_chunks_.size());
    ue.fuzzy_alive_counts.reserve(fuzzy_chunks_.size());
    for (const auto &c : fuzzy_chunks_) {
        ue.fuzzy_bits.push_back(c.alive_bits);
        ue.fuzzy_alive_counts.push_back(c.alive_count);
    }
    push_undo_entry(std::move(ue));
}

void ScannerEngine::push_write_undo(std::vector<WriteBackup> backups, const std::string &label) {
    if (backups.empty()) return;
    UndoEntry ue;
    ue.kind = UndoEntry::Kind::WriteBytes;
    ue.label = label;
    ue.writes = std::move(backups);
    push_undo_entry(std::move(ue));
}

bool ScannerEngine::undo(std::string &desc_out) {
    if (undo_stack_.empty()) {
        desc_out = "nothing to undo";
        return false;
    }
    UndoEntry ue = std::move(undo_stack_.back());
    undo_stack_.pop_back();

    if (ue.kind == UndoEntry::Kind::WriteBytes) {
        if (ue.writes.empty()) {
            desc_out = ue.label;
            return true;
        }
        std::vector<BatchMemOp> ops(ue.writes.size());
        for (size_t i = 0; i < ue.writes.size(); ++i) {
            ops[i].addr = ue.writes[i].addr;
            ops[i].buf = &ue.writes[i].old_raw;
            ops[i].len = value_type_size(ue.writes[i].type);
        }
        size_t restored = backend_.write_batch(ops);
        if (!fuzzy_active_ && !enc_active_ && !results_.empty()) {
            for (size_t i = 0; i < ue.writes.size(); ++i) {
                if (ops[i].result != static_cast<ssize_t>(ops[i].len)) continue;
                uint64_t ua = untag_addr(ue.writes[i].addr);
                for (auto &r : results_) {
                    if (untag_addr(r.addr) == ua) {
                        r.raw_val = ue.writes[i].old_raw;
                    }
                }
            }
            refresh_rel_keys(results_);
        }
        desc_out = ue.label + " (restored=" + std::to_string(restored) + ")";
        return true;
    }

    if (ue.kind == UndoEntry::Kind::ScanList) {
        drop_fuzzy();
        bisect_backup_.clear();
        active_type_ = ue.type;
        results_ = std::move(ue.scan_results);
        desc_out = ue.label;
        return true;
    }

    if (ue.kind == UndoEntry::Kind::FuzzyBits) {
        if (fuzzy_chunks_.size() != ue.fuzzy_bits.size()) {
            desc_out = "fuzzy snapshot no longer active";
            return false;
        }
        bisect_backup_.clear();
        fuzzy_active_ = true;
        enc_active_ = false;
        results_.clear();
        active_type_ = ue.type;
        for (size_t i = 0; i < fuzzy_chunks_.size(); ++i) {
            fuzzy_chunks_[i].alive_bits = std::move(ue.fuzzy_bits[i]);
            fuzzy_chunks_[i].alive_count = ue.fuzzy_alive_counts[i];
        }
        desc_out = ue.label;
        return true;
    }

    desc_out = "unknown undo entry";
    return false;
}

size_t ScannerEngine::result_count() const {
    if (fuzzy_active_ || enc_active_) return fuzzy_count();
    return results_.size();
}

size_t ScannerEngine::fuzzy_count() const {
    size_t total = 0;
    for (const auto &c : fuzzy_chunks_) total += c.alive_count;
    return total;
}

uint64_t ScannerEngine::decode_entry_raw(const ScanEntry &e) {
    return decode_enc_raw(e.type, e.enc, e.raw_val);
}

uint64_t ScannerEngine::encode_entry_val(const ScanEntry &e, uint64_t plain_raw) {
    return encode_enc_val(e.type, e.enc, plain_raw);
}

std::string ScannerEngine::format_enc_tag(const ScanEntry &e) {
    return kmem::format_enc_tag(e.type, e.enc);
}

void ScannerEngine::refresh_rel_keys(std::vector<ScanEntry> &entries) const {
    std::vector<size_t> idxs;
    idxs.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].enc.mode == EncMode::XorRelAddr) idxs.push_back(i);
    }
    if (idxs.empty()) return;

    std::vector<uint64_t> kbufs(idxs.size(), 0);
    std::vector<BatchMemOp> kops(idxs.size());
    for (size_t j = 0; j < idxs.size(); ++j) {
        const auto &e = entries[idxs[j]];
        kops[j].addr = static_cast<uint64_t>(static_cast<int64_t>(e.addr) + e.enc.key_off);
        kops[j].buf = &kbufs[j];
        kops[j].len = value_type_size(e.type);
        kops[j].result = -1;
    }
    backend_.read_batch(kops);
    for (size_t j = 0; j < idxs.size(); ++j) {
        if (kops[j].result == static_cast<ssize_t>(kops[j].len)) {
            entries[idxs[j]].enc.key = kbufs[j] & mask_for_type(entries[idxs[j]].type);
        }
    }
}

void ScannerEngine::read_batched_entries(std::vector<ScanEntry> &entries) const {
    if (entries.empty()) return;
    std::vector<uint64_t> bufs(entries.size(), 0);
    std::vector<BatchMemOp> ops(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        ops[i].addr = entries[i].addr;
        ops[i].buf = &bufs[i];
        ops[i].len = value_type_size(entries[i].type);
        ops[i].result = -1;
    }
    backend_.read_batch(ops);
    for (size_t i = 0; i < entries.size(); ++i) {
        if (ops[i].result == static_cast<ssize_t>(ops[i].len)) {
            entries[i].prev_val = entries[i].raw_val;
            entries[i].raw_val = bufs[i] & mask_for_type(entries[i].type);
        }
    }
    refresh_rel_keys(entries);
}

bool ScannerEngine::search_exact(ValueType type, const std::string &expr, uint32_t region_mask, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }

    uint64_t xor_target_raw = 0;
    size_t xor_max_off = 0;
    std::string xor_err;
    bool is_xor_rel = try_parse_xor_rel_expr(type, expr, xor_target_raw, xor_max_off, xor_err);
    if (is_xor_rel && !xor_err.empty()) {
        err_out = xor_err;
        return false;
    }

    ValueFilter flt;
    if (!is_xor_rel && !parse_value_filter(type, expr, flt)) {
        err_out = "invalid value expression";
        return false;
    }

    auto t0 = std::chrono::steady_clock::now();
    snapshot_scan_for_undo("SEARCH");
    clear();
    active_type_ = type;

    size_t skipped_pages = 0, total_pages = 0;
    auto spans = backend_.get_present_spans(region_mask, true, false, &skipped_pages, &total_pages);
    auto chunks = split_spans_to_chunks(spans, KMEM_MAX_CHUNK);

    last_stats_ = ScanStats{};
    last_stats_.total_pages = total_pages;
    last_stats_.skipped_pages = skipped_pages;

    if (chunks.empty()) {
        auto t1 = std::chrono::steady_clock::now();
        last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return true;
    }

    unsigned num_threads = choose_worker_count(chunks.size());
    std::vector<std::vector<ScanEntry>> local_hits(num_threads);
    std::vector<size_t> local_bytes(num_threads, 0);
    std::atomic<size_t> next_idx{0};
    std::atomic<size_t> total_hits{0};

    const size_t sz = value_type_size(type);
    const size_t step = scan_step_for(type);
    const uint64_t mask = mask_for_type(type);
    const bool is_flt = is_float_type(type);
    const double target_f = is_flt ? raw_to_double(type, xor_target_raw) : 0.0;
    const double flt_eps = (type == ValueType::F32)
                               ? std::max(1e-3, std::fabs(target_f) * 1e-5)
                               : std::max(1e-5, std::fabs(target_f) * 1e-7);

    auto worker = [&](unsigned tid) {
        std::vector<uint8_t> buf;
        auto &out = local_hits[tid];
        size_t bytes = 0;
        while (total_hits.load(std::memory_order_relaxed) < MAX_SCAN_RESULTS) {
            size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= chunks.size()) break;
            const auto &ck = chunks[idx];
            size_t len = static_cast<size_t>(ck.end - ck.start);
            buf.resize(len);
            ssize_t got = backend_.read_mem(ck.start, buf.data(), len);
            if (got > 0) {
                size_t nbytes = static_cast<size_t>(got);
                bytes += nbytes;
                if (!is_xor_rel) {
                    scan_buffer_exact(buf.data(), nbytes, ck.start, ck.tag, flt, out, total_hits);
                } else if (nbytes >= sz) {
                    for (size_t off = 0; off + sz <= nbytes; off += step) {
                        uint64_t val = read_raw_from_ptr(type, buf.data() + off) & mask;
                        for (size_t step_off = 4; step_off <= xor_max_off; step_off += 4) {
                            int32_t deltas[2] = {-static_cast<int32_t>(step_off),
                                                 static_cast<int32_t>(step_off)};
                            bool matched = false;
                            for (int32_t d : deltas) {
                                int64_t kpos = static_cast<int64_t>(off) + d;
                                if (kpos < 0 || static_cast<size_t>(kpos) + sz > nbytes) continue;
                                uint64_t k = read_raw_from_ptr(type, buf.data() + kpos) & mask;
                                if (k == 0) continue;
                                uint64_t dec = (val ^ k) & mask;
                                bool ok = false;
                                if (is_flt) {
                                    double dv = raw_to_double(type, dec);
                                    ok = std::isfinite(dv) && std::fabs(dv - target_f) <= flt_eps;
                                } else {
                                    ok = (dec == xor_target_raw);
                                }
                                if (ok) {
                                    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) return;
                                    ScanEntry se;
                                    se.addr = ck.start + off;
                                    se.type = type;
                                    se.raw_val = val;
                                    se.prev_val = val;
                                    se.region_tag = ck.tag;
                                    se.enc.mode = EncMode::XorRelAddr;
                                    se.enc.key = k;
                                    se.enc.key_off = d;
                                    out.push_back(se);
                                    total_hits.fetch_add(1, std::memory_order_relaxed);
                                    matched = true;
                                    break;
                                }
                            }
                            if (matched) break;
                        }
                    }
                }
            }
        }
        local_bytes[tid] = bytes;
    };

    if (num_threads <= 1) {
        worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (unsigned t = 0; t < num_threads; ++t) threads.emplace_back(worker, t);
        for (auto &th : threads) th.join();
    }

    size_t sum_hits = 0;
    size_t sum_bytes = 0;
    for (unsigned t = 0; t < num_threads; ++t) {
        sum_hits += local_hits[t].size();
        sum_bytes += local_bytes[t];
    }
    results_.reserve(std::min(sum_hits, MAX_SCAN_RESULTS));
    for (unsigned t = 0; t < num_threads; ++t) {
        for (const auto &e : local_hits[t]) {
            if (results_.size() >= MAX_SCAN_RESULTS) break;
            results_.push_back(e);
        }
        std::vector<ScanEntry>().swap(local_hits[t]);
    }
    std::sort(results_.begin(), results_.end(), [](const ScanEntry &a, const ScanEntry &b) {
        return a.addr < b.addr;
    });

    auto t1 = std::chrono::steady_clock::now();
    last_stats_.scanned_bytes = sum_bytes;
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

bool ScannerEngine::refine_exact(ValueType type, const std::string &expr, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }
    if (enc_active_) {
        return enc_refine(type, expr, err_out);
    }
    ValueFilter flt;
    if (!parse_value_filter(type, expr, flt)) {
        err_out = "invalid value expression";
        return false;
    }
    if (fuzzy_active_) {
        err_out = "fuzzy snapshot active; run a fuzzy op first";
        return false;
    }

    auto t0 = std::chrono::steady_clock::now();
    snapshot_scan_for_undo("REFINE");
    bisect_backup_.clear();
    active_type_ = type;
    if (results_.empty()) return true;

    for (auto &e : results_) {
        if (e.enc.mode == EncMode::None) e.type = type;
    }
    read_batched_entries(results_);

    std::vector<ScanEntry> kept;
    kept.reserve(results_.size() / 4 + 16);
    for (const auto &e : results_) {
        uint64_t val_to_match = (e.enc.mode != EncMode::None) ? decode_entry_raw(e) : e.raw_val;
        if (match_filter(flt, val_to_match)) {
            kept.push_back(e);
        }
    }
    results_ = std::move(kept);

    auto t1 = std::chrono::steady_clock::now();
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

bool ScannerEngine::capture_snapshot_chunks(ValueType type, uint32_t region_mask, std::string &err_out) {
    active_type_ = type;
    fuzzy_step_ = scan_step_for(type);
    size_t sz = value_type_size(type);

    size_t skipped_pages = 0, total_pages = 0;
    auto spans = backend_.get_present_spans(region_mask, true, false, &skipped_pages, &total_pages);
    auto chunks = split_spans_to_chunks(spans, KMEM_MAX_CHUNK);

    last_stats_ = ScanStats{};
    last_stats_.total_pages = total_pages;
    last_stats_.skipped_pages = skipped_pages;

    size_t total_bytes = 0;
    for (const auto &ck : chunks) {
        if (total_bytes >= MAX_FUZZY_SNAPSHOT_BYTES) break;
        size_t remain_budget = MAX_FUZZY_SNAPSHOT_BYTES - total_bytes;
        size_t len = static_cast<size_t>(std::min<uint64_t>(ck.end - ck.start, remain_budget));
        if (len < sz) continue;

        FuzzyChunk chunk;
        chunk.start = ck.start;
        chunk.end = ck.start + len;
        chunk.tag = ck.tag;
        chunk.data.resize(len);
        ssize_t got = backend_.read_mem(ck.start, chunk.data.data(), len);
        if (got >= static_cast<ssize_t>(sz)) {
            chunk.data.resize(static_cast<size_t>(got));
            chunk.end = ck.start + static_cast<uint64_t>(got);
            size_t slots = ((static_cast<size_t>(got) - sz) / fuzzy_step_) + 1;
            chunk.alive_bits.assign((slots + 7) / 8, 0xFF);
            size_t rem = slots & 7;
            if (rem != 0) {
                chunk.alive_bits.back() = static_cast<uint8_t>((1u << rem) - 1u);
            }
            chunk.alive_count = slots;
            total_bytes += chunk.data.size();
            fuzzy_chunks_.push_back(std::move(chunk));
        }
    }

    if (fuzzy_chunks_.empty()) {
        err_out = "no readable matching rw-p regions";
        return false;
    }
    last_stats_.scanned_bytes = total_bytes;
    return true;
}

bool ScannerEngine::fuzzy_init(ValueType type, uint32_t region_mask, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }
    auto t0 = std::chrono::steady_clock::now();
    snapshot_scan_for_undo("SEARCH");
    clear();
    if (!capture_snapshot_chunks(type, region_mask, err_out)) return false;
    fuzzy_active_ = true;
    auto t1 = std::chrono::steady_clock::now();
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

size_t ScannerEngine::materialize_fuzzy_chunks(std::vector<ScanEntry> &out) {
    out.clear();
    size_t sz = value_type_size(active_type_);
    for (const auto &c : fuzzy_chunks_) {
        if (c.alive_count == 0 || c.data.size() < sz) continue;
        size_t slots = ((c.data.size() - sz) / fuzzy_step_) + 1;
        for (size_t i = 0; i < slots; ++i) {
            if (!get_bit(c.alive_bits, i)) continue;
            size_t off = i * fuzzy_step_;
            ScanEntry se;
            se.addr = c.start + off;
            se.type = active_type_;
            se.raw_val = read_raw_from_ptr(active_type_, c.data.data() + off);
            se.prev_val = se.raw_val;
            se.region_tag = c.tag;
            out.push_back(se);
            if (out.size() >= MAX_SCAN_RESULTS) return out.size();
        }
    }
    return out.size();
}

bool ScannerEngine::fuzzy_refine(FuzzyOp op, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }
    auto t0 = std::chrono::steady_clock::now();
    bisect_backup_.clear();

    if (fuzzy_active_) {
        size_t pre_alive = fuzzy_count();
        if (pre_alive <= MAX_UNDO_SCAN_RESULTS) {
            std::vector<ScanEntry> prev_list;
            prev_list.reserve(pre_alive);
            materialize_fuzzy_chunks(prev_list);
            UndoEntry ue;
            ue.kind = UndoEntry::Kind::ScanList;
            ue.label = "FUZZY";
            ue.type = active_type_;
            ue.scan_results = std::move(prev_list);
            push_undo_entry(std::move(ue));
        } else {
            snapshot_fuzzy_for_undo("FUZZY");
        }
        size_t sz = value_type_size(active_type_);
        unsigned num_threads = choose_worker_count(fuzzy_chunks_.size());
        std::atomic<size_t> next_idx{0};
        std::atomic<size_t> total_alive{0};

        auto worker = [&]() {
            std::vector<uint8_t> cur;
            while (true) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= fuzzy_chunks_.size()) break;
                auto &c = fuzzy_chunks_[idx];
                if (c.alive_count == 0) continue;

                cur.resize(c.data.size());
                ssize_t got = backend_.read_mem(c.start, cur.data(), c.data.size());
                if (got < static_cast<ssize_t>(sz)) {
                    c.alive_count = 0;
                    continue;
                }
                size_t max_slots = ((static_cast<size_t>(got) - sz) / fuzzy_step_) + 1;
                size_t chunk_slots = ((c.data.size() - sz) / fuzzy_step_) + 1;
                size_t slots = std::min(max_slots, chunk_slots);

                size_t kept = 0;
                switch (active_type_) {
                    case ValueType::I8:  kept = fuzzy_dispatch_op<int8_t>(c, cur.data(), slots, fuzzy_step_, op); break;
                    case ValueType::I16: kept = fuzzy_dispatch_op<int16_t>(c, cur.data(), slots, fuzzy_step_, op); break;
                    case ValueType::I32: kept = fuzzy_dispatch_op<int32_t>(c, cur.data(), slots, fuzzy_step_, op); break;
                    case ValueType::I64: kept = fuzzy_dispatch_op<int64_t>(c, cur.data(), slots, fuzzy_step_, op); break;
                    case ValueType::F32: kept = fuzzy_dispatch_op<float>(c, cur.data(), slots, fuzzy_step_, op); break;
                    case ValueType::F64: kept = fuzzy_dispatch_op<double>(c, cur.data(), slots, fuzzy_step_, op); break;
                }
                for (size_t i = slots; i < chunk_slots; ++i) {
                    clear_bit(c.alive_bits, i);
                }
                c.alive_count = kept;
                total_alive.fetch_add(kept, std::memory_order_relaxed);
            }
        };

        if (num_threads <= 1) {
            worker();
        } else {
            std::vector<std::thread> threads;
            threads.reserve(num_threads);
            for (unsigned t = 0; t < num_threads; ++t) threads.emplace_back(worker);
            for (auto &th : threads) th.join();
        }

        if (total_alive.load(std::memory_order_relaxed) <= FUZZY_MATERIALIZE_LIMIT) {
            materialize_fuzzy_chunks(results_);
            drop_fuzzy();
            if (!undo_stack_.empty() && undo_stack_.back().kind == UndoEntry::Kind::FuzzyBits) {
                undo_stack_.pop_back();
            }
        }
        auto t1 = std::chrono::steady_clock::now();
        last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return true;
    }

    if (results_.empty()) return true;
    snapshot_scan_for_undo("FUZZY");
    read_batched_entries(results_);
    std::vector<ScanEntry> kept;
    kept.reserve(results_.size() / 2 + 16);
    for (const auto &e : results_) {
        if (match_fuzzy_op(e.type, op, e.prev_val, e.raw_val)) {
            kept.push_back(e);
        }
    }
    results_ = std::move(kept);
    auto t1 = std::chrono::steady_clock::now();
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

bool ScannerEngine::enc_init(ValueType type, const std::string &expr, uint32_t region_mask, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }
    uint64_t v1_raw = 0;
    if (!parse_value_bytes(type, expr, v1_raw)) {
        err_out = "invalid initial value";
        return false;
    }
    auto t0 = std::chrono::steady_clock::now();
    snapshot_scan_for_undo("ENC_INIT");
    clear();
    if (!capture_snapshot_chunks(type, region_mask, err_out)) return false;
    enc_active_ = true;
    fuzzy_active_ = false;
    enc_v1_raw_ = v1_raw & mask_for_type(type);
    auto t1 = std::chrono::steady_clock::now();
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

bool ScannerEngine::enc_refine(ValueType type, const std::string &expr, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }
    if (!enc_active_) {
        return refine_exact(type, expr, err_out);
    }
    uint64_t v2_raw = 0;
    if (!parse_value_bytes(active_type_, expr, v2_raw)) {
        err_out = "invalid refine value";
        return false;
    }
    v2_raw &= mask_for_type(active_type_);

    auto t0 = std::chrono::steady_clock::now();
    bisect_backup_.clear();
    const ValueType vt = active_type_;
    const size_t sz = value_type_size(vt);
    const uint64_t mask = mask_for_type(vt);
    const bool is_flt = is_float_type(vt);

    // If user hasn't changed the value yet, keep unchanged snapshot slots to prune noise.
    if (v2_raw == enc_v1_raw_) {
        unsigned num_threads = choose_worker_count(fuzzy_chunks_.size());
        std::atomic<size_t> next_idx{0};
        auto worker = [&]() {
            std::vector<uint8_t> cur;
            while (true) {
                size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                if (idx >= fuzzy_chunks_.size()) break;
                auto &c = fuzzy_chunks_[idx];
                if (c.alive_count == 0) continue;
                cur.resize(c.data.size());
                ssize_t got = backend_.read_mem(c.start, cur.data(), c.data.size());
                if (got < static_cast<ssize_t>(sz)) {
                    c.alive_count = 0;
                    continue;
                }
                size_t max_slots = ((static_cast<size_t>(got) - sz) / fuzzy_step_) + 1;
                size_t chunk_slots = ((c.data.size() - sz) / fuzzy_step_) + 1;
                size_t slots = std::min(max_slots, chunk_slots);
                size_t kept = 0;
                for (size_t i = 0; i < slots; ++i) {
                    if (!get_bit(c.alive_bits, i)) continue;
                    size_t off = i * fuzzy_step_;
                    uint64_t r1 = read_raw_from_ptr(vt, c.data.data() + off) & mask;
                    uint64_t r2 = read_raw_from_ptr(vt, cur.data() + off) & mask;
                    if (r1 == r2) ++kept;
                    else clear_bit(c.alive_bits, i);
                }
                for (size_t i = slots; i < chunk_slots; ++i) clear_bit(c.alive_bits, i);
                c.alive_count = kept;
            }
        };
        if (num_threads <= 1) {
            worker();
        } else {
            std::vector<std::thread> threads;
            threads.reserve(num_threads);
            for (unsigned t = 0; t < num_threads; ++t) threads.emplace_back(worker);
            for (auto &th : threads) th.join();
        }
        auto t1 = std::chrono::steady_clock::now();
        last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        return true;
    }

    // Distinct second sample (v2 != v1): infer XOR const / adjacent-key XOR / linear transform.
    unsigned num_threads = choose_worker_count(fuzzy_chunks_.size());
    std::vector<std::vector<ScanEntry>> local_hits(num_threads);
    std::atomic<size_t> next_idx{0};
    std::atomic<size_t> total_hits{0};

    const bool check_rel = (vt == ValueType::I32 || vt == ValueType::F32 ||
                            vt == ValueType::I64 || vt == ValueType::F64);
    const double v1f = is_flt ? raw_to_double(vt, enc_v1_raw_) : 0.0;
    const double v2f = is_flt ? raw_to_double(vt, v2_raw) : 0.0;
    const double dvf = v2f - v1f;
    const double feps1 = is_flt ? ((vt == ValueType::F32) ? std::max(1e-3, std::fabs(v1f) * 1e-4)
                                                          : std::max(1e-5, std::fabs(v1f) * 1e-6))
                                : 0.0;
    const double feps2 = is_flt ? ((vt == ValueType::F32) ? std::max(1e-3, std::fabs(v2f) * 1e-4)
                                                          : std::max(1e-5, std::fabs(v2f) * 1e-6))
                                : 0.0;
    const __int128 v1i = is_flt ? 0 : static_cast<__int128>(raw_to_i64(vt, enc_v1_raw_));
    const __int128 v2i = is_flt ? 0 : static_cast<__int128>(raw_to_i64(vt, v2_raw));
    const __int128 dvi = v2i - v1i;
    static const int32_t kRelDeltas[] = {-4, 4, -8, 8};
    static const double kFloatMuls[] = {1.0, -1.0, 2.0, -2.0, 4.0, -4.0, 8.0, -8.0, 10.0, -10.0, 100.0, -100.0};

    auto worker = [&](unsigned tid) {
        std::vector<uint8_t> cur;
        auto &out = local_hits[tid];
        while (total_hits.load(std::memory_order_relaxed) < MAX_SCAN_RESULTS) {
            size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= fuzzy_chunks_.size()) break;
            const auto &c = fuzzy_chunks_[idx];
            if (c.alive_count == 0) continue;

            cur.resize(c.data.size());
            ssize_t got = backend_.read_mem(c.start, cur.data(), c.data.size());
            if (got < static_cast<ssize_t>(sz)) continue;
            size_t nbytes = static_cast<size_t>(got);
            size_t max_slots = ((nbytes - sz) / fuzzy_step_) + 1;
            size_t chunk_slots = ((c.data.size() - sz) / fuzzy_step_) + 1;
            size_t slots = std::min(max_slots, chunk_slots);

            for (size_t i = 0; i < slots; ++i) {
                if (!get_bit(c.alive_bits, i)) continue;
                size_t off = i * fuzzy_step_;
                uint64_t r1 = read_raw_from_ptr(vt, c.data.data() + off) & mask;
                uint64_t r2 = read_raw_from_ptr(vt, cur.data() + off) & mask;
                if (r1 == r2) continue;

                bool hit = false;
                ScanEntry se;
                se.addr = c.start + off;
                se.type = vt;
                se.raw_val = r2;
                se.prev_val = r1;
                se.region_tag = c.tag;

                // 0) Plaintext (unencrypted) match so checking "加密值" never misses plain values
                if (is_flt) {
                    double r1f = raw_to_double(vt, r1);
                    double r2f = raw_to_double(vt, r2);
                    if (std::isfinite(r1f) && std::isfinite(r2f) &&
                        std::fabs(r1f - v1f) <= feps1 && std::fabs(r2f - v2f) <= feps2) {
                        se.enc.mode = EncMode::None;
                        hit = true;
                    }
                } else if (r1 == enc_v1_raw_ && r2 == v2_raw) {
                    se.enc.mode = EncMode::None;
                    hit = true;
                }

                // 1) Constant XOR key (skip key == 0 which is plain value)
                if (!hit) {
                    uint64_t k1 = (r1 ^ enc_v1_raw_) & mask;
                    uint64_t k2 = (r2 ^ v2_raw) & mask;
                    if (k1 != 0 && k1 == k2) {
                        se.enc.mode = EncMode::XorConst;
                        se.enc.key = k1;
                        hit = true;
                    }
                }

                // 2) Adjacent-key XOR (e.g. ObscuredInt / rotating struct key)
                if (!hit && check_rel) {
                    for (int32_t d : kRelDeltas) {
                        int64_t kp = static_cast<int64_t>(off) + d;
                        if (kp < 0 || static_cast<size_t>(kp) + sz > nbytes) continue;
                        uint64_t rk1 = read_raw_from_ptr(vt, c.data.data() + kp) & mask;
                        uint64_t rk2 = read_raw_from_ptr(vt, cur.data() + kp) & mask;
                        if (rk1 == 0 || rk2 == 0) continue;
                        uint64_t d1 = (r1 ^ rk1) & mask;
                        uint64_t d2 = (r2 ^ rk2) & mask;
                        bool ok_pair = false;
                        if (is_flt) {
                            double df1 = raw_to_double(vt, d1);
                            double df2 = raw_to_double(vt, d2);
                            ok_pair = std::isfinite(df1) && std::isfinite(df2) &&
                                      std::fabs(df1 - v1f) <= feps1 && std::fabs(df2 - v2f) <= feps2;
                        } else {
                            ok_pair = (d1 == enc_v1_raw_ && d2 == v2_raw);
                        }
                        if (ok_pair) {
                            se.enc.mode = EncMode::XorRelAddr;
                            se.enc.key = rk2;
                            se.enc.key_off = d;
                            hit = true;
                            break;
                        }
                    }
                }

                // 3) Linear / offset / scaling transform (r = a * v + b)
                if (!hit && !is_flt && dvi != 0) {
                    __int128 r1i = static_cast<__int128>(raw_to_i64(vt, r1));
                    __int128 r2i = static_cast<__int128>(raw_to_i64(vt, r2));
                    __int128 dri = r2i - r1i;
                    if (dri != 0 && (dri % dvi) == 0) {
                        __int128 mul = dri / dvi;
                        if (mul != 0 && mul >= -1000 && mul <= 1000) {
                            __int128 add = r1i - mul * v1i;
                            if (!(mul == 1 && add == 0) &&
                                add >= INT64_MIN && add <= INT64_MAX) {
                                se.enc.mode = EncMode::Linear;
                                se.enc.mul = static_cast<int64_t>(mul);
                                se.enc.add = static_cast<int64_t>(add);
                                hit = true;
                            }
                        }
                    }
                } else if (!hit && is_flt && std::isfinite(v1f) && std::isfinite(v2f) && dvf != 0.0) {
                    double r1f = raw_to_double(vt, r1);
                    double r2f = raw_to_double(vt, r2);
                    if (std::isfinite(r1f) && std::isfinite(r2f)) {
                        double drf = r2f - r1f;
                        for (double m : kFloatMuls) {
                            double eps = (vt == ValueType::F32)
                                             ? std::max(1e-2, std::fabs(m * dvf) * 1e-4)
                                             : std::max(1e-4, std::fabs(m * dvf) * 1e-6);
                            if (std::fabs(drf - m * dvf) <= eps) {
                                double addf = r1f - m * v1f;
                                if (!(m == 1.0 && std::fabs(addf) <= eps)) {
                                    se.enc.mode = EncMode::Linear;
                                    se.enc.fmul = m;
                                    se.enc.fadd = addf;
                                    hit = true;
                                }
                                break;
                            }
                        }
                    }
                }

                if (hit) {
                    if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) break;
                    out.push_back(se);
                    total_hits.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    };

    if (num_threads <= 1) {
        worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (unsigned t = 0; t < num_threads; ++t) threads.emplace_back(worker, t);
        for (auto &th : threads) th.join();
    }

    results_.clear();
    size_t sum_hits = 0;
    for (unsigned t = 0; t < num_threads; ++t) sum_hits += local_hits[t].size();
    results_.reserve(std::min(sum_hits, MAX_SCAN_RESULTS));
    for (unsigned t = 0; t < num_threads; ++t) {
        for (const auto &e : local_hits[t]) {
            if (results_.size() >= MAX_SCAN_RESULTS) break;
            results_.push_back(e);
        }
        std::vector<ScanEntry>().swap(local_hits[t]);
    }
    std::sort(results_.begin(), results_.end(), [](const ScanEntry &a, const ScanEntry &b) {
        return a.addr < b.addr;
    });

    drop_fuzzy();
    auto t1 = std::chrono::steady_clock::now();
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

bool ScannerEngine::search_group(const std::string &expr, uint32_t region_mask, std::string &err_out) {
    if (!backend_.is_target_alive()) {
        err_out = "target process not attached or dead";
        return false;
    }
    std::vector<GroupTerm> terms;
    size_t span = 512;
    bool ordered = false;
    if (!parse_group_expr(expr, terms, span, ordered)) {
        err_out = "invalid group syntax (e.g. 100D;200D;3.5F::64)";
        return false;
    }

    auto t0 = std::chrono::steady_clock::now();
    snapshot_scan_for_undo("GROUP");
    clear();
    active_type_ = terms[0].filter.type;

    size_t skipped_pages = 0, total_pages = 0;
    auto spans = backend_.get_present_spans(region_mask, true, false, &skipped_pages, &total_pages);
    auto chunks = split_spans_to_chunks(spans, KMEM_MAX_CHUNK);

    last_stats_ = ScanStats{};
    last_stats_.total_pages = total_pages;
    last_stats_.skipped_pages = skipped_pages;

    if (chunks.empty()) return true;

    unsigned num_threads = choose_worker_count(chunks.size());
    std::vector<std::vector<ScanEntry>> local_hits(num_threads);
    std::atomic<size_t> next_idx{0};
    std::atomic<size_t> total_hits{0};

    auto worker = [&](unsigned tid) {
        std::vector<uint8_t> buf;
        auto &out = local_hits[tid];
        while (total_hits.load(std::memory_order_relaxed) < MAX_SCAN_RESULTS) {
            size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= chunks.size()) break;
            const auto &ck = chunks[idx];
            size_t len = static_cast<size_t>(ck.end - ck.start);
            buf.resize(len);
            ssize_t got = backend_.read_mem(ck.start, buf.data(), len);
            if (got < 8) continue;

            size_t nbytes = static_cast<size_t>(got);
            size_t sz0 = value_type_size(terms[0].filter.type);
            size_t step0 = scan_step_for(terms[0].filter.type);
            for (size_t off0 = 0; off0 + sz0 <= nbytes; off0 += step0) {
                uint64_t raw0 = read_raw_from_ptr(terms[0].filter.type, buf.data() + off0);
                if (!match_filter(terms[0].filter, raw0)) continue;

                size_t w_lo = ordered ? off0 : (off0 > span ? off0 - span + 1 : 0);
                size_t w_hi = std::min(nbytes, off0 + span);
                std::vector<std::pair<size_t, size_t>> matched;
                matched.reserve(terms.size());
                matched.push_back({0, off0});

                bool ok = true;
                size_t cur_cursor = off0 + std::min<size_t>(sz0, 4);
                for (size_t ti = 1; ti < terms.size(); ++ti) {
                    const ValueFilter &tf = terms[ti].filter;
                    size_t tsz = value_type_size(tf.type);
                    size_t tstep = scan_step_for(tf.type);
                    size_t s_from = ordered ? cur_cursor : ((w_lo + tstep - 1) / tstep) * tstep;
                    bool found = false;
                    for (size_t p = s_from; p + tsz <= w_hi; p += tstep) {
                        bool used = false;
                        for (const auto &m : matched) {
                            if (m.second == p) { used = true; break; }
                        }
                        if (used) continue;
                        uint64_t r = read_raw_from_ptr(tf.type, buf.data() + p);
                        if (match_filter(tf, r)) {
                            matched.push_back({ti, p});
                            cur_cursor = p + std::min<size_t>(tsz, 4);
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        ok = false;
                        break;
                    }
                }

                if (ok) {
                    for (const auto &m : matched) {
                        if (total_hits.load(std::memory_order_relaxed) >= MAX_SCAN_RESULTS) break;
                        const ValueFilter &tf = terms[m.first].filter;
                        uint64_t addr = ck.start + m.second;
                        bool dup = false;
                        for (size_t prev = out.size() > 8 ? out.size() - 8 : 0; prev < out.size(); ++prev) {
                            if (out[prev].addr == addr && out[prev].type == tf.type) {
                                dup = true;
                                break;
                            }
                        }
                        if (dup) continue;
                        ScanEntry se;
                        se.addr = addr;
                        se.type = tf.type;
                        se.raw_val = read_raw_from_ptr(tf.type, buf.data() + m.second);
                        se.prev_val = se.raw_val;
                        se.region_tag = ck.tag;
                        out.push_back(se);
                        total_hits.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    };

    if (num_threads <= 1) {
        worker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(num_threads);
        for (unsigned t = 0; t < num_threads; ++t) threads.emplace_back(worker, t);
        for (auto &th : threads) th.join();
    }

    for (unsigned t = 0; t < num_threads; ++t) {
        for (const auto &e : local_hits[t]) {
            if (results_.size() >= MAX_SCAN_RESULTS) break;
            results_.push_back(e);
        }
        std::vector<ScanEntry>().swap(local_hits[t]);
    }
    std::sort(results_.begin(), results_.end(), [](const ScanEntry &a, const ScanEntry &b) {
        return a.addr < b.addr;
    });

    auto t1 = std::chrono::steady_clock::now();
    last_stats_.elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return true;
}

size_t ScannerEngine::filter_stable(int samples, int interval_ms) {
    if (fuzzy_active_ || results_.empty()) return results_.size();
    snapshot_scan_for_undo("FILTER_STABLE");
    bisect_backup_.clear();
    if (samples < 2) samples = 2;
    if (interval_ms < 50) interval_ms = 50;

    read_batched_entries(results_);
    std::vector<uint64_t> baseline(results_.size());
    std::vector<bool> stable(results_.size(), true);
    for (size_t i = 0; i < results_.size(); ++i) baseline[i] = results_[i].raw_val;

    for (int s = 1; s < samples; ++s) {
        std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
        read_batched_entries(results_);
        for (size_t i = 0; i < results_.size(); ++i) {
            if (stable[i] && results_[i].raw_val != baseline[i]) {
                stable[i] = false;
            }
        }
    }

    std::vector<ScanEntry> kept;
    kept.reserve(results_.size());
    for (size_t i = 0; i < results_.size(); ++i) {
        if (stable[i]) kept.push_back(results_[i]);
    }
    results_ = std::move(kept);
    return results_.size();
}

size_t ScannerEngine::bisect_apply_plus1(std::string &err_out) {
    if (fuzzy_active_) {
        err_out = "refine fuzzy results first";
        return 0;
    }
    if (results_.size() < 2) {
        err_out = "need at least 2 results to bisect";
        return 0;
    }
    if (!bisect_backup_.empty()) {
        bisect_revert();
    }

    read_batched_entries(results_);
    size_t half = results_.size() / 2;
    std::vector<uint64_t> next_vals(half, 0);
    std::vector<BatchMemOp> ops;
    std::vector<size_t> op_idx;
    ops.reserve(half);
    op_idx.reserve(half);

    for (size_t i = 0; i < half; ++i) {
        const ScanEntry &e = results_[i];
        if (!plus_one_raw(e.type, e.raw_val, next_vals[i])) continue;
        BatchMemOp op;
        op.addr = e.addr;
        op.buf = &next_vals[i];
        op.len = value_type_size(e.type);
        ops.push_back(op);
        op_idx.push_back(i);
    }

    backend_.write_batch(ops);
    size_t modified = 0;
    bisect_backup_.reserve(ops.size());
    for (size_t k = 0; k < ops.size(); ++k) {
        if (ops[k].result == static_cast<ssize_t>(ops[k].len)) {
            const ScanEntry &e = results_[op_idx[k]];
            bisect_backup_.push_back({e.addr, e.type, e.raw_val});
            ++modified;
        }
    }
    if (!bisect_backup_.empty()) {
        push_write_undo(bisect_backup_, "BISECT_TEST");
    }
    return modified;
}

size_t ScannerEngine::bisect_revert() {
    if (bisect_backup_.empty()) return 0;
    std::vector<BatchMemOp> ops(bisect_backup_.size());
    for (size_t i = 0; i < bisect_backup_.size(); ++i) {
        ops[i].addr = bisect_backup_[i].addr;
        ops[i].buf = &bisect_backup_[i].old_raw;
        ops[i].len = value_type_size(bisect_backup_[i].type);
    }
    size_t restored = backend_.write_batch(ops);
    bisect_backup_.clear();
    return restored;
}

size_t ScannerEngine::bisect_keep_half(bool first_half, bool auto_revert) {
    if (auto_revert && !bisect_backup_.empty()) {
        bisect_revert();
    } else {
        bisect_backup_.clear();
    }
    if (results_.size() < 2) return results_.size();
    snapshot_scan_for_undo("BISECT_KEEP");

    size_t half = results_.size() / 2;
    if (first_half) {
        results_.resize(half);
    } else {
        std::vector<ScanEntry> next(results_.begin() + static_cast<std::ptrdiff_t>(half), results_.end());
        results_ = std::move(next);
    }
    return results_.size();
}

size_t ScannerEngine::write_indices(const std::vector<size_t> &indices, const std::string &val_str) {
    if (fuzzy_active_ || enc_active_ || results_.empty()) return 0;
    std::vector<size_t> valid_indices;
    valid_indices.reserve(indices.size());
    for (size_t idx : indices) {
        if (idx >= results_.size()) continue;
        uint64_t dummy = 0;
        if (parse_value_bytes(results_[idx].type, val_str, dummy)) valid_indices.push_back(idx);
    }
    if (valid_indices.empty()) return 0;

    refresh_rel_keys(results_);

    // Prevent symmetric XorRelAddr pairs (key @ X+d, hidden @ X-d) from cancelling out on bulk write:
    // if both halves are in this batch, skip the key half (enc_key_off > 0).
    std::vector<size_t> filtered_indices;
    filtered_indices.reserve(valid_indices.size());
    for (size_t idx : valid_indices) {
        const auto &e = results_[idx];
        bool skip_partner = false;
        if (e.enc.mode == EncMode::XorRelAddr && e.enc.key_off > 0) {
            uint64_t partner_addr = static_cast<uint64_t>(static_cast<int64_t>(untag_addr(e.addr)) + e.enc.key_off);
            for (size_t jdx : valid_indices) {
                if (jdx == idx) continue;
                const auto &o = results_[jdx];
                if (o.enc.mode == EncMode::XorRelAddr &&
                    untag_addr(o.addr) == partner_addr &&
                    o.enc.key_off == -e.enc.key_off) {
                    skip_partner = true;
                    break;
                }
            }
        }
        if (!skip_partner) filtered_indices.push_back(idx);
    }
    valid_indices.swap(filtered_indices);

    std::vector<uint64_t> raw_vals(valid_indices.size(), 0);
    std::vector<uint64_t> old_vals(valid_indices.size(), 0);
    std::vector<BatchMemOp> rops(valid_indices.size());
    std::vector<BatchMemOp> ops(valid_indices.size());
    for (size_t k = 0; k < valid_indices.size(); ++k) {
        size_t idx = valid_indices[k];
        uint64_t plain_raw = 0;
        parse_value_bytes(results_[idx].type, val_str, plain_raw);
        raw_vals[k] = encode_entry_val(results_[idx], plain_raw);
        rops[k].addr = results_[idx].addr;
        rops[k].buf = &old_vals[k];
        rops[k].len = value_type_size(results_[idx].type);
        ops[k].addr = results_[idx].addr;
        ops[k].buf = &raw_vals[k];
        ops[k].len = rops[k].len;
    }
    backend_.read_batch(rops);
    backend_.write_batch(ops);

    size_t wrote = 0;
    std::vector<WriteBackup> backups;
    backups.reserve(ops.size());
    for (size_t k = 0; k < ops.size(); ++k) {
        if (ops[k].result == static_cast<ssize_t>(ops[k].len)) {
            size_t idx = valid_indices[k];
            uint64_t prev = (rops[k].result == static_cast<ssize_t>(rops[k].len)) ? old_vals[k] : results_[idx].raw_val;
            backups.push_back({results_[idx].addr, results_[idx].type, prev});
            results_[idx].prev_val = prev;
            results_[idx].raw_val = raw_vals[k];
            ++wrote;
        }
    }
    if (!backups.empty()) push_write_undo(std::move(backups), "WRITE_LIST");
    return wrote;
}

size_t ScannerEngine::write_all(const std::string &val_str) {
    if (fuzzy_active_ || enc_active_ || results_.empty()) return 0;
    std::vector<size_t> all_idx(results_.size());
    for (size_t i = 0; i < results_.size(); ++i) all_idx[i] = i;
    return write_indices(all_idx, val_str);
}

std::vector<ScanEntry> ScannerEngine::get_results_slice(size_t offset, size_t limit) {
    std::vector<ScanEntry> slice;
    if (fuzzy_active_ || enc_active_ || offset >= results_.size()) return slice;
    size_t end = std::min(results_.size(), offset + limit);
    slice.assign(results_.begin() + static_cast<std::ptrdiff_t>(offset),
                 results_.begin() + static_cast<std::ptrdiff_t>(end));
    read_batched_entries(slice);
    for (size_t i = 0; i < slice.size(); ++i) {
        results_[offset + i].raw_val = slice[i].raw_val;
        results_[offset + i].enc.key = slice[i].enc.key;
    }
    return slice;
}

} // namespace kmem
