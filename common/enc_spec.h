#pragma once

#include "mem_backend.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace kmem {

enum class EncMode : uint8_t {
    None = 0,
    XorConst,
    Linear,
    XorRelAddr,
};

struct EncSpec {
    EncMode mode = EncMode::None;
    uint64_t key = 0;
    int64_t mul = 1;
    int64_t add = 0;
    double fmul = 1.0;
    double fadd = 0.0;
    int32_t key_off = 0;

    bool is_encrypted() const { return mode != EncMode::None; }
};

inline bool enc_is_float_type(ValueType t) {
    return t == ValueType::F32 || t == ValueType::F64;
}

inline uint64_t enc_mask_for_type(ValueType t) {
    switch (t) {
        case ValueType::I8:  return 0xFFULL;
        case ValueType::I16: return 0xFFFFULL;
        case ValueType::I32:
        case ValueType::F32: return 0xFFFFFFFFULL;
        case ValueType::I64:
        case ValueType::F64: return 0xFFFFFFFFFFFFFFFFULL;
    }
    return 0xFFFFFFFFULL;
}

inline double enc_raw_to_double(ValueType t, uint64_t raw) {
    switch (t) {
        case ValueType::I8:  { int8_t v = 0; std::memcpy(&v, &raw, 1); return static_cast<double>(v); }
        case ValueType::I16: { int16_t v = 0; std::memcpy(&v, &raw, 2); return static_cast<double>(v); }
        case ValueType::I32: { int32_t v = 0; std::memcpy(&v, &raw, 4); return static_cast<double>(v); }
        case ValueType::I64: { int64_t v = 0; std::memcpy(&v, &raw, 8); return static_cast<double>(v); }
        case ValueType::F32: { float v = 0.0f; std::memcpy(&v, &raw, 4); return static_cast<double>(v); }
        case ValueType::F64: { double v = 0.0; std::memcpy(&v, &raw, 8); return v; }
    }
    return 0.0;
}

inline int64_t enc_raw_to_i64(ValueType t, uint64_t raw) {
    switch (t) {
        case ValueType::I8:  { int8_t v = 0; std::memcpy(&v, &raw, 1); return v; }
        case ValueType::I16: { int16_t v = 0; std::memcpy(&v, &raw, 2); return v; }
        case ValueType::I32: { int32_t v = 0; std::memcpy(&v, &raw, 4); return v; }
        case ValueType::I64: { int64_t v = 0; std::memcpy(&v, &raw, 8); return v; }
        default: return 0;
    }
}

inline uint64_t enc_i64_to_raw(ValueType t, int64_t v) {
    uint64_t raw = 0;
    switch (t) {
        case ValueType::I8:  { int8_t b = static_cast<int8_t>(v); std::memcpy(&raw, &b, 1); break; }
        case ValueType::I16: { int16_t w = static_cast<int16_t>(v); std::memcpy(&raw, &w, 2); break; }
        case ValueType::I32: { int32_t d = static_cast<int32_t>(v); std::memcpy(&raw, &d, 4); break; }
        case ValueType::I64: { std::memcpy(&raw, &v, 8); break; }
        default: break;
    }
    return raw;
}

inline uint64_t enc_double_to_raw(ValueType t, double v) {
    uint64_t raw = 0;
    if (t == ValueType::F32) {
        float f = static_cast<float>(v);
        std::memcpy(&raw, &f, 4);
    } else if (t == ValueType::F64) {
        std::memcpy(&raw, &v, 8);
    }
    return raw;
}

inline uint64_t decode_enc_raw(ValueType t, const EncSpec &enc, uint64_t raw_val) {
    uint64_t mask = enc_mask_for_type(t);
    switch (enc.mode) {
        case EncMode::None:
            return raw_val & mask;
        case EncMode::XorConst:
        case EncMode::XorRelAddr:
            return (raw_val ^ enc.key) & mask;
        case EncMode::Linear: {
            if (enc_is_float_type(t)) {
                double rv = enc_raw_to_double(t, raw_val);
                double dv = (enc.fmul != 0.0) ? ((rv - enc.fadd) / enc.fmul) : rv;
                return enc_double_to_raw(t, dv);
            }
            int64_t rv = enc_raw_to_i64(t, raw_val);
            int64_t dv = (enc.mul != 0) ? ((rv - enc.add) / enc.mul) : rv;
            return enc_i64_to_raw(t, dv) & mask;
        }
    }
    return raw_val & mask;
}

inline uint64_t encode_enc_val(ValueType t, const EncSpec &enc, uint64_t plain_raw) {
    uint64_t mask = enc_mask_for_type(t);
    switch (enc.mode) {
        case EncMode::None:
            return plain_raw & mask;
        case EncMode::XorConst:
        case EncMode::XorRelAddr:
            return ((plain_raw & mask) ^ enc.key) & mask;
        case EncMode::Linear: {
            if (enc_is_float_type(t)) {
                double pv = enc_raw_to_double(t, plain_raw);
                double rv = pv * enc.fmul + enc.fadd;
                return enc_double_to_raw(t, rv);
            }
            int64_t pv = enc_raw_to_i64(t, plain_raw);
            int64_t rv = pv * enc.mul + enc.add;
            return enc_i64_to_raw(t, rv) & mask;
        }
    }
    return plain_raw & mask;
}

inline std::string format_enc_tag(ValueType t, const EncSpec &enc) {
    char buf[48];
    switch (enc.mode) {
        case EncMode::None:
            return "";
        case EncMode::XorConst:
            return "XOR";
        case EncMode::XorRelAddr:
            std::snprintf(buf, sizeof(buf), "X%+d", enc.key_off);
            return buf;
        case EncMode::Linear:
            if (enc_is_float_type(t)) return "LIN";
            if (enc.mul == 1) {
                std::snprintf(buf, sizeof(buf), "%+lld", static_cast<long long>(enc.add));
            } else if (enc.add == 0) {
                std::snprintf(buf, sizeof(buf), "x%lld", static_cast<long long>(enc.mul));
            } else {
                std::snprintf(buf, sizeof(buf), "x%lld%+lld",
                              static_cast<long long>(enc.mul),
                              static_cast<long long>(enc.add));
            }
            return buf;
    }
    return "";
}

} // namespace kmem
