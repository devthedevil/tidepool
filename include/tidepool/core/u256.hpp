// SPDX-License-Identifier: MIT
// 256-bit unsigned integer with the exact semantics the EVM uses for uint256.
//
// Arithmetic wraps modulo 2^256 (Solidity `unchecked` semantics); the checked
// helpers used by the AMM math throw tidepool::Revert where the Solidity code
// would revert. mul_div / mul_div_up compute floor/ceil(a*b/d) on the full
// 512-bit product, matching Uniswap's FullMath bit for bit.
#pragma once

#include <array>
#include <bit>
#include <compare>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace tidepool {

// 128-bit integers are a GCC/Clang extension; __extension__ keeps -Wpedantic quiet.
__extension__ typedef unsigned __int128 u128;
__extension__ typedef __int128 i128;

/// Thrown wherever the on-chain code would `revert`.
struct Revert : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class U256 {
public:
    // Little-endian limbs: w[0] is the least significant 64 bits.
    std::array<std::uint64_t, 4> w{0, 0, 0, 0};

    constexpr U256() = default;
    constexpr U256(std::uint64_t v) : w{v, 0, 0, 0} {}  // NOLINT(implicit)
    static constexpr U256 from_u128(u128 v) {
        U256 r;
        r.w[0] = static_cast<std::uint64_t>(v);
        r.w[1] = static_cast<std::uint64_t>(v >> 64);
        return r;
    }
    static constexpr U256 from_limbs(std::uint64_t l0, std::uint64_t l1, std::uint64_t l2,
                                     std::uint64_t l3) {
        U256 r;
        r.w = {l0, l1, l2, l3};
        return r;
    }
    static constexpr U256 max() { return from_limbs(~0ULL, ~0ULL, ~0ULL, ~0ULL); }
    /// 2^n for n in [0, 255].
    static constexpr U256 pow2(unsigned n) {
        U256 r;
        r.w[n / 64] = 1ULL << (n % 64);
        return r;
    }

    [[nodiscard]] constexpr bool is_zero() const { return (w[0] | w[1] | w[2] | w[3]) == 0; }
    [[nodiscard]] constexpr bool fits_u128() const { return (w[2] | w[3]) == 0; }
    [[nodiscard]] constexpr bool fits_u64() const { return (w[1] | w[2] | w[3]) == 0; }
    [[nodiscard]] constexpr u128 as_u128() const { return (u128(w[1]) << 64) | w[0]; }
    [[nodiscard]] constexpr std::uint64_t as_u64() const { return w[0]; }

    /// Number of significant bits (0 for zero).
    [[nodiscard]] constexpr unsigned bit_length() const {
        for (int i = 3; i >= 0; --i)
            if (w[i]) return static_cast<unsigned>(i * 64 + (64 - std::countl_zero(w[i])));
        return 0;
    }
    [[nodiscard]] constexpr bool bit(unsigned n) const { return (w[n / 64] >> (n % 64)) & 1ULL; }

    [[nodiscard]] double to_double() const;
    [[nodiscard]] long double to_long_double() const;
    /// Nearest-below integer for a non-negative finite value < 2^256.
    static U256 from_long_double(long double v);

    [[nodiscard]] std::string to_string() const;           // decimal
    [[nodiscard]] std::string to_hex() const;              // 0x-prefixed, no leading zeros
    static U256 from_string(std::string_view s);           // decimal or 0x-hex

    friend constexpr bool operator==(const U256&, const U256&) = default;
    friend constexpr std::strong_ordering operator<=>(const U256& a, const U256& b) {
        for (int i = 3; i >= 0; --i)
            if (a.w[i] != b.w[i]) return a.w[i] <=> b.w[i];
        return std::strong_ordering::equal;
    }

    // ---- wrapping arithmetic (mod 2^256) ----
    friend constexpr U256 operator+(const U256& a, const U256& b) {
        U256 r;
        unsigned char carry = 0;
        for (int i = 0; i < 4; ++i) {
            u128 s = u128(a.w[i]) + b.w[i] + carry;
            r.w[i] = static_cast<std::uint64_t>(s);
            carry = static_cast<unsigned char>(s >> 64);
        }
        return r;
    }
    friend constexpr U256 operator-(const U256& a, const U256& b) {
        U256 r;
        std::uint64_t borrow = 0;
        for (int i = 0; i < 4; ++i) {
            u128 d = u128(a.w[i]) - b.w[i] - borrow;
            r.w[i] = static_cast<std::uint64_t>(d);
            borrow = static_cast<std::uint64_t>(d >> 64) & 1ULL;
        }
        return r;
    }
    friend constexpr U256 operator*(const U256& a, const U256& b) {
        U256 r;
        for (int i = 0; i < 4; ++i) {
            if (!a.w[i]) continue;
            std::uint64_t carry = 0;
            for (int j = 0; i + j < 4; ++j) {
                u128 p = u128(a.w[i]) * b.w[j] + r.w[i + j] + carry;
                r.w[i + j] = static_cast<std::uint64_t>(p);
                carry = static_cast<std::uint64_t>(p >> 64);
            }
        }
        return r;
    }
    friend U256 operator/(const U256& a, const U256& b);
    friend U256 operator%(const U256& a, const U256& b);

    friend constexpr U256 operator<<(const U256& a, unsigned n) {
        if (n >= 256) return U256{};
        U256 r;
        const unsigned limb = n / 64, sh = n % 64;
        for (int i = 3; i >= static_cast<int>(limb); --i) {
            std::uint64_t v = a.w[i - limb] << sh;
            if (sh && i - static_cast<int>(limb) - 1 >= 0) v |= a.w[i - limb - 1] >> (64 - sh);
            r.w[i] = v;
        }
        return r;
    }
    friend constexpr U256 operator>>(const U256& a, unsigned n) {
        if (n >= 256) return U256{};
        U256 r;
        const unsigned limb = n / 64, sh = n % 64;
        for (unsigned i = 0; i + limb < 4; ++i) {
            std::uint64_t v = a.w[i + limb] >> sh;
            if (sh && i + limb + 1 < 4) v |= a.w[i + limb + 1] << (64 - sh);
            r.w[i] = v;
        }
        return r;
    }
    friend constexpr U256 operator&(const U256& a, const U256& b) {
        return from_limbs(a.w[0] & b.w[0], a.w[1] & b.w[1], a.w[2] & b.w[2], a.w[3] & b.w[3]);
    }
    friend constexpr U256 operator|(const U256& a, const U256& b) {
        return from_limbs(a.w[0] | b.w[0], a.w[1] | b.w[1], a.w[2] | b.w[2], a.w[3] | b.w[3]);
    }
    U256& operator+=(const U256& o) { return *this = *this + o; }
    U256& operator-=(const U256& o) { return *this = *this - o; }
};

/// Full 512-bit product a*b split into (lo, hi).
struct U512 {
    U256 lo, hi;
};
U512 mul_wide(const U256& a, const U256& b);

/// q = floor(n / d), r = n mod d. Throws Revert on d == 0.
void divmod(const U256& n, const U256& d, U256& q, U256& r);

/// floor(a*b/d) with a 512-bit intermediate. Reverts if d == 0 or the result overflows 256 bits.
U256 mul_div(const U256& a, const U256& b, const U256& d);
/// ceil(a*b/d). Reverts as mul_div, and if the rounded result overflows.
U256 mul_div_up(const U256& a, const U256& b, const U256& d);
/// ceil(a/d) (UnsafeMath.divRoundingUp). Reverts on d == 0.
U256 div_up(const U256& a, const U256& d);

// Checked helpers mirroring Solidity 0.8 overflow checks.
U256 checked_add(const U256& a, const U256& b);
U256 checked_sub(const U256& a, const U256& b);

inline constexpr U256 kQ96 = U256::pow2(96);
inline constexpr U256 kQ128 = U256::pow2(128);
inline constexpr U256 kMaxU160 = U256::from_limbs(~0ULL, ~0ULL, 0xFFFFFFFFULL, 0);

}  // namespace tidepool
