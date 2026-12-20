// SPDX-License-Identifier: MIT
#include "tidepool/core/u256.hpp"

#include <algorithm>
#include <cmath>

namespace tidepool {
namespace {

// Knuth, TAOCP vol. 2, Algorithm D (as in Hacker's Delight "divmnu"), with 64-bit
// limbs and 128-bit intermediates. u has m limbs, v has n limbs with v[n-1] != 0,
// m >= n >= 1. Writes m-n+1 quotient limbs to q and n remainder limbs to r.
void divmnu64(const std::uint64_t* u, int m, const std::uint64_t* v, int n, std::uint64_t* q,
              std::uint64_t* r) {
    constexpr u128 kBase = u128(1) << 64;
    if (n == 1) {
        u128 rem = 0;
        for (int j = m - 1; j >= 0; --j) {
            u128 cur = (rem << 64) | u[j];
            q[j] = static_cast<std::uint64_t>(cur / v[0]);
            rem = cur % v[0];
        }
        r[0] = static_cast<std::uint64_t>(rem);
        return;
    }

    const int s = std::countl_zero(v[n - 1]);  // normalise so the top bit of v is set
    std::uint64_t vn[8], un[9];
    for (int i = n - 1; i > 0; --i)
        vn[i] = (v[i] << s) | (s ? v[i - 1] >> (64 - s) : 0);
    vn[0] = v[0] << s;
    un[m] = s ? u[m - 1] >> (64 - s) : 0;
    for (int i = m - 1; i > 0; --i)
        un[i] = (u[i] << s) | (s ? u[i - 1] >> (64 - s) : 0);
    un[0] = u[0] << s;

    for (int j = m - n; j >= 0; --j) {
        const u128 num = (u128(un[j + n]) << 64) | un[j + n - 1];
        u128 qhat = num / vn[n - 1];
        u128 rhat = num % vn[n - 1];
        while (qhat >= kBase || qhat * vn[n - 2] > ((rhat << 64) | un[j + n - 2])) {
            --qhat;
            rhat += vn[n - 1];
            if (rhat >= kBase) break;
        }
        // Multiply and subtract.
        i128 k = 0;
        i128 t = 0;
        for (int i = 0; i < n; ++i) {
            const u128 p = qhat * vn[i];
            t = i128(un[i + j]) - k - i128(static_cast<std::uint64_t>(p));
            un[i + j] = static_cast<std::uint64_t>(t);
            k = i128(p >> 64) - (t >> 64);
        }
        t = i128(un[j + n]) - k;
        un[j + n] = static_cast<std::uint64_t>(t);

        q[j] = static_cast<std::uint64_t>(qhat);
        if (t < 0) {  // subtracted too much: add back
            --q[j];
            u128 c = 0;
            for (int i = 0; i < n; ++i) {
                const u128 sum = u128(un[i + j]) + vn[i] + c;
                un[i + j] = static_cast<std::uint64_t>(sum);
                c = sum >> 64;
            }
            un[j + n] += static_cast<std::uint64_t>(c);
        }
    }
    for (int i = 0; i < n - 1; ++i)
        r[i] = (un[i] >> s) | (s ? un[i + 1] << (64 - s) : 0);
    r[n - 1] = un[n - 1] >> s;
}

int significant_limbs(const std::uint64_t* x, int len) {
    while (len > 0 && x[len - 1] == 0) --len;
    return len;
}

// Divide an up-to-8-limb numerator by a 4-limb divisor; quotient limbs above 3 are
// returned through q_hi_nonzero so callers can detect 256-bit overflow.
void div_limbs(const std::uint64_t* num, int num_len, const U256& d, U256& q, U256& r,
               bool& q_overflow) {
    const int n = significant_limbs(d.w.data(), 4);
    if (n == 0) throw Revert("division by zero");
    const int m = significant_limbs(num, num_len);
    q = U256{};
    r = U256{};
    q_overflow = false;
    if (m < n) {  // numerator < divisor
        for (int i = 0; i < m; ++i) r.w[i] = num[i];
        return;
    }
    std::uint64_t qbuf[9] = {};
    std::uint64_t rbuf[4] = {};
    divmnu64(num, m, d.w.data(), n, qbuf, rbuf);
    for (int i = 0; i < 4; ++i) q.w[i] = qbuf[i];
    for (int i = 4; i <= m - n; ++i)
        if (qbuf[i]) q_overflow = true;
    for (int i = 0; i < n; ++i) r.w[i] = rbuf[i];
}

}  // namespace

U512 mul_wide(const U256& a, const U256& b) {
    std::uint64_t out[8] = {};
    for (int i = 0; i < 4; ++i) {
        if (!a.w[i]) continue;
        std::uint64_t carry = 0;
        for (int j = 0; j < 4; ++j) {
            const u128 p = u128(a.w[i]) * b.w[j] + out[i + j] + carry;
            out[i + j] = static_cast<std::uint64_t>(p);
            carry = static_cast<std::uint64_t>(p >> 64);
        }
        out[i + 4] = carry;
    }
    U512 r;
    for (int i = 0; i < 4; ++i) {
        r.lo.w[i] = out[i];
        r.hi.w[i] = out[i + 4];
    }
    return r;
}

void divmod(const U256& n, const U256& d, U256& q, U256& r) {
    bool overflow = false;
    div_limbs(n.w.data(), 4, d, q, r, overflow);
}

U256 operator/(const U256& a, const U256& b) {
    U256 q, r;
    divmod(a, b, q, r);
    return q;
}
U256 operator%(const U256& a, const U256& b) {
    U256 q, r;
    divmod(a, b, q, r);
    return r;
}

U256 mul_div(const U256& a, const U256& b, const U256& d) {
    if (d.is_zero()) throw Revert("mul_div: zero denominator");
    const U512 p = mul_wide(a, b);
    // Fast path: product fits in 256 bits.
    if (p.hi.is_zero()) return p.lo / d;
    if (p.hi >= d) throw Revert("mul_div: overflow");
    std::uint64_t num[8];
    for (int i = 0; i < 4; ++i) {
        num[i] = p.lo.w[i];
        num[i + 4] = p.hi.w[i];
    }
    U256 q, r;
    bool overflow = false;
    div_limbs(num, 8, d, q, r, overflow);
    if (overflow) throw Revert("mul_div: overflow");
    return q;
}

U256 mul_div_up(const U256& a, const U256& b, const U256& d) {
    if (d.is_zero()) throw Revert("mul_div_up: zero denominator");
    const U512 p = mul_wide(a, b);
    if (!p.hi.is_zero() && p.hi >= d) throw Revert("mul_div_up: overflow");
    std::uint64_t num[8];
    for (int i = 0; i < 4; ++i) {
        num[i] = p.lo.w[i];
        num[i + 4] = p.hi.w[i];
    }
    U256 q, r;
    bool overflow = false;
    div_limbs(num, 8, d, q, r, overflow);
    if (overflow) throw Revert("mul_div_up: overflow");
    if (!r.is_zero()) {
        if (q == U256::max()) throw Revert("mul_div_up: overflow");
        q += U256{1};
    }
    return q;
}

U256 div_up(const U256& a, const U256& d) {
    U256 q, r;
    divmod(a, d, q, r);
    return r.is_zero() ? q : q + U256{1};
}

U256 checked_add(const U256& a, const U256& b) {
    U256 s = a + b;
    if (s < a) throw Revert("checked_add: overflow");
    return s;
}
U256 checked_sub(const U256& a, const U256& b) {
    if (b > a) throw Revert("checked_sub: underflow");
    return a - b;
}

long double U256::to_long_double() const {
    long double r = 0.0L;
    for (int i = 3; i >= 0; --i) r = r * 18446744073709551616.0L + static_cast<long double>(w[i]);
    return r;
}
double U256::to_double() const { return static_cast<double>(to_long_double()); }

U256 U256::from_long_double(long double v) {
    if (!(v >= 0.0L)) return U256{};
    if (v < 1.0L) return U256{};
    int exp = 0;
    const long double mant = std::frexp(v, &exp);  // v = mant * 2^exp, mant in [0.5, 1)
    if (exp > 256) throw Revert("from_long_double: overflow");
    // Take 64 significant bits of the mantissa, then shift into place.
    const auto bits = static_cast<std::uint64_t>(std::ldexp(mant, 64));
    U256 r{bits};
    return exp >= 64 ? (r << static_cast<unsigned>(exp - 64)) : (r >> static_cast<unsigned>(64 - exp));
}

std::string U256::to_string() const {
    if (is_zero()) return "0";
    std::string s;
    U256 x = *this;
    const U256 ten19{10000000000000000000ULL};
    while (!x.is_zero()) {
        U256 q, r;
        divmod(x, ten19, q, r);
        std::uint64_t chunk = r.w[0];
        for (int i = 0; i < 19; ++i) {
            s.push_back(static_cast<char>('0' + chunk % 10));
            chunk /= 10;
            if (q.is_zero() && chunk == 0) break;
        }
        x = q;
    }
    std::reverse(s.begin(), s.end());
    return s;
}

std::string U256::to_hex() const {
    static constexpr char kDigits[] = "0123456789abcdef";
    if (is_zero()) return "0x0";
    std::string s;
    for (int i = 255; i >= 0; i -= 4) {
        const unsigned nib = static_cast<unsigned>(((*this) >> static_cast<unsigned>(i - 3)).w[0] & 0xF);
        if (s.empty() && nib == 0) continue;
        s.push_back(kDigits[nib]);
    }
    return "0x" + s;
}

U256 U256::from_string(std::string_view s) {
    U256 r;
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        for (char c : s.substr(2)) {
            unsigned d;
            if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
            else throw std::invalid_argument("bad hex digit");
            r = (r << 4) | U256{d};
        }
        return r;
    }
    const U256 ten{10};
    for (char c : s) {
        if (c < '0' || c > '9') throw std::invalid_argument("bad decimal digit");
        r = r * ten + U256{static_cast<std::uint64_t>(c - '0')};
    }
    return r;
}

}  // namespace tidepool
