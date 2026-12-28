#pragma once
#include <kin/core/types.hpp>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace kin::gpu {
// The float an IEEE half holds.
inline f32 from_half(u16 h) {
    const u32 sign = static_cast<u32>(h >> 15) << 31;
    const u32 exponent = (h >> 10) & 31u, mantissa = h & 1023u;
    u32 bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else { // subnormal: normalised
            u32 e = 113, m = mantissa;
            while (!(m & 1024u)) {
                m <<= 1;
                --e;
            }
            bits = sign | (e << 23) | ((m & 1023u) << 13);
        }
    } else if (exponent == 31) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
    f32 x;
    std::memcpy(&x, &bits, sizeof(x));
    return x;
}

// An IEEE half of `x` (round to nearest, clamped to what a half holds).
inline u16 to_half(f32 x) {
    u32 bits;
    std::memcpy(&bits, &x, sizeof(bits));
    const u32 sign = (bits >> 16) & 0x8000u;
    if (!(x == x)) {
        return static_cast<u16>(sign | 0x7e00u);
    }
    x = std::clamp(std::abs(x), 0.0f, 65504.0f);
    std::memcpy(&bits, &x, sizeof(bits));
    const i32 exponent = static_cast<i32>((bits >> 23) & 0xffu) - 127 + 15;
    if (exponent <= 0) {
        if (exponent < -10) {
            return static_cast<u16>(sign);
        }
        const u32 mantissa = (bits & 0x7fffffu) | 0x800000u;
        const u32 shift = static_cast<u32>(14 - exponent);
        return static_cast<u16>(sign | ((mantissa + (1u << (shift - 1))) >> shift));
    }
    const u32 rounded = (bits & 0x7fffffu) + 0x1000u;
    return static_cast<u16>(sign | (static_cast<u32>(exponent) << 10) + (rounded >> 13));
}

} // namespace kin::gpu
