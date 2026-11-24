#pragma once

#include <cstdint>
#include <cstring>

namespace rknn_fp16 {

inline uint16_t floatToHalf(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));

    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t mantissa = bits & 0x007fffffu;
    const int32_t exponent = static_cast<int32_t>((bits >> 23) & 0xffu);

    if (exponent == 0xff) {
        if (mantissa == 0) {
            return static_cast<uint16_t>(sign | 0x7c00u);
        }
        const uint32_t half_mantissa = mantissa >> 13;
        return static_cast<uint16_t>(sign | 0x7c00u | half_mantissa | (half_mantissa == 0));
    }

    int32_t half_exponent = exponent - 127 + 15;
    if (half_exponent >= 0x1f) {
        return static_cast<uint16_t>(sign | 0x7c00u);
    }

    if (half_exponent <= 0) {
        if (half_exponent < -10) {
            return static_cast<uint16_t>(sign);
        }

        uint32_t shifted_mantissa = mantissa | 0x00800000u;
        const int32_t shift = 1 - half_exponent + 13;
        uint32_t half_mantissa = shifted_mantissa >> shift;
        const uint32_t round_bit = 1u << (shift - 1);
        if ((shifted_mantissa & round_bit) &&
            ((shifted_mantissa & (round_bit - 1)) || (half_mantissa & 1u))) {
            ++half_mantissa;
        }
        return static_cast<uint16_t>(sign | half_mantissa);
    }

    uint32_t half_mantissa = mantissa >> 13;
    const uint32_t round_bits = mantissa & 0x1fffu;
    if (round_bits > 0x1000u || (round_bits == 0x1000u && (half_mantissa & 1u))) {
        ++half_mantissa;
        if (half_mantissa == 0x400u) {
            half_mantissa = 0;
            ++half_exponent;
            if (half_exponent >= 0x1f) {
                return static_cast<uint16_t>(sign | 0x7c00u);
            }
        }
    }

    return static_cast<uint16_t>(sign |
                                 (static_cast<uint32_t>(half_exponent) << 10) |
                                 half_mantissa);
}

inline float halfToFloat(uint16_t value) {
    const uint32_t sign = static_cast<uint32_t>(value & 0x8000u) << 16;
    uint32_t exponent = (value >> 10) & 0x1fu;
    uint32_t mantissa = value & 0x03ffu;

    uint32_t bits = sign;
    if (exponent == 0) {
        if (mantissa != 0) {
            int32_t normalized_exponent = 1;
            while ((mantissa & 0x0400u) == 0) {
                mantissa <<= 1;
                --normalized_exponent;
            }
            mantissa &= 0x03ffu;
            exponent = static_cast<uint32_t>(normalized_exponent + 127 - 15);
            bits |= (exponent << 23) | (mantissa << 13);
        }
    } else if (exponent == 0x1f) {
        bits |= 0x7f800000u | (mantissa << 13);
    } else {
        exponent = exponent + 127 - 15;
        bits |= (exponent << 23) | (mantissa << 13);
    }

    float result = 0.0f;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

}  // namespace rknn_fp16
