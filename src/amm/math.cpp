// SPDX-License-Identifier: MIT
#include "tidepool/amm/math.hpp"

#include <cmath>

namespace tidepool::amm {
namespace {

U256 hex128(std::uint64_t hi, std::uint64_t lo) { return U256::from_limbs(lo, hi, 0, 0); }

// Constants from TickMath.sol: 2^128 / sqrt(1.0001)^(2^i), for i = 0..19.
const U256 kTickFactors[20] = {
    hex128(0xfffcb933bd6fad37ULL, 0xaa2d162d1a594001ULL),
    hex128(0xfff97272373d4132ULL, 0x59a46990580e213aULL),
    hex128(0xfff2e50f5f656932ULL, 0xef12357cf3c7fdccULL),
    hex128(0xffe5caca7e10e4e6ULL, 0x1c3624eaa0941cd0ULL),
    hex128(0xffcb9843d60f6159ULL, 0xc9db58835c926644ULL),
    hex128(0xff973b41fa98c081ULL, 0x472e6896dfb254c0ULL),
    hex128(0xff2ea16466c96a38ULL, 0x43ec78b326b52861ULL),
    hex128(0xfe5dee046a99a2a8ULL, 0x11c461f1969c3053ULL),
    hex128(0xfcbe86c7900a88aeULL, 0xdcffc83b479aa3a4ULL),
    hex128(0xf987a7253ac41317ULL, 0x6f2b074cf7815e54ULL),
    hex128(0xf3392b0822b70005ULL, 0x940c7a398e4b70f3ULL),
    hex128(0xe7159475a2c29b74ULL, 0x43b29c7fa6e889d9ULL),
    hex128(0xd097f3bdfd2022b8ULL, 0x845ad8f792aa5825ULL),
    hex128(0xa9f746462d870fdfULL, 0x8a65dc1f90e061e5ULL),
    hex128(0x70d869a156d2a1b8ULL, 0x90bb3df62baf32f7ULL),
    hex128(0x31be135f97d08fd9ULL, 0x81231505542fcfa6ULL),
    hex128(0x09aa508b5b7a84e1ULL, 0xc677de54f3e99bc9ULL),
    hex128(0x005d6af8dedb8119ULL, 0x6699c329225ee604ULL),
    hex128(0x00002216e584f5faULL, 0x1ea926041bedfe98ULL),
    hex128(0x00000000048a1703ULL, 0x91f7dc42444e8fa2ULL),
};

constexpr std::uint32_t kFeeDen = kFeeDenominator;

U256 to_uint160(const U256& x) {
    if (x > kMaxU160) throw Revert("SafeCast: uint160 overflow");
    return x;
}

}  // namespace

// ------------------------------------------------------------------ TickMath

U256 get_sqrt_ratio_at_tick(int tick) {
    const unsigned abs_tick = static_cast<unsigned>(tick < 0 ? -static_cast<long>(tick) : tick);
    if (abs_tick > static_cast<unsigned>(kMaxTick)) throw Revert("T");

    U256 ratio = (abs_tick & 0x1) ? kTickFactors[0] : U256::pow2(128);
    for (unsigned i = 1; i < 20; ++i)
        if (abs_tick & (1u << i)) ratio = (ratio * kTickFactors[i]) >> 128;
    if (tick > 0) ratio = U256::max() / ratio;

    // Downcast from Q128.128 to Q128.96, rounding up so get_tick_at_sqrt_ratio is consistent.
    const U256 low32_mask{0xFFFFFFFFULL};
    return (ratio >> 32) + (((ratio & low32_mask).is_zero()) ? U256{0} : U256{1});
}

int get_tick_at_sqrt_ratio(const U256& sqrt_price_x96) {
    if (sqrt_price_x96 < kMinSqrtRatio || sqrt_price_x96 >= kMaxSqrtRatio) throw Revert("R");
    // Estimate from floating point, then correct exactly. The estimate is within a tick or
    // two, so the correction loops run at most a couple of iterations.
    const long double ratio = sqrt_price_x96.to_long_double() / 79228162514264337593543950336.0L;
    const long double est = 2.0L * std::log(ratio) / std::log(1.0001L);
    int t = static_cast<int>(std::floor(est));
    if (t < kMinTick) t = kMinTick;
    if (t > kMaxTick) t = kMaxTick;
    while (t > kMinTick && get_sqrt_ratio_at_tick(t) > sqrt_price_x96) --t;
    while (t < kMaxTick && get_sqrt_ratio_at_tick(t + 1) <= sqrt_price_x96) ++t;
    return t;
}

// ------------------------------------------------------------- SqrtPriceMath

U256 get_next_sqrt_price_from_amount0_rounding_up(const U256& sqrt_px96, u128 liquidity,
                                                  const U256& amount, bool add) {
    if (amount.is_zero()) return sqrt_px96;
    const U256 numerator1 = U256::from_u128(liquidity) << 96;
    const U512 wide = mul_wide(amount, sqrt_px96);
    const bool product_fits = wide.hi.is_zero();
    const U256 product = wide.lo;

    if (add) {
        if (product_fits) {
            const U256 denominator = numerator1 + product;
            if (denominator >= numerator1)  // no 256-bit overflow
                return mul_div_up(numerator1, sqrt_px96, denominator);
        }
        // Fallback with less precision: numerator1 / (numerator1 / sqrtP + amount).
        return div_up(numerator1, checked_add(numerator1 / sqrt_px96, amount));
    }
    if (!product_fits || !(numerator1 > product)) throw Revert("price underflow");
    const U256 denominator = numerator1 - product;
    return to_uint160(mul_div_up(numerator1, sqrt_px96, denominator));
}

U256 get_next_sqrt_price_from_amount1_rounding_down(const U256& sqrt_px96, u128 liquidity,
                                                    const U256& amount, bool add) {
    const U256 liq = U256::from_u128(liquidity);
    if (add) {
        const U256 quotient =
            amount <= kMaxU160 ? (amount << 96) / liq : mul_div(amount, kQ96, liq);
        return to_uint160(checked_add(sqrt_px96, quotient));
    }
    const U256 quotient =
        amount <= kMaxU160 ? div_up(amount << 96, liq) : mul_div_up(amount, kQ96, liq);
    if (!(sqrt_px96 > quotient)) throw Revert("price underflow");
    return sqrt_px96 - quotient;
}

U256 get_next_sqrt_price_from_input(const U256& sqrt_px96, u128 liquidity, const U256& amount_in,
                                    bool zero_for_one) {
    if (sqrt_px96.is_zero() || liquidity == 0) throw Revert("zero price or liquidity");
    return zero_for_one
               ? get_next_sqrt_price_from_amount0_rounding_up(sqrt_px96, liquidity, amount_in, true)
               : get_next_sqrt_price_from_amount1_rounding_down(sqrt_px96, liquidity, amount_in, true);
}

U256 get_next_sqrt_price_from_output(const U256& sqrt_px96, u128 liquidity,
                                     const U256& amount_out, bool zero_for_one) {
    if (sqrt_px96.is_zero() || liquidity == 0) throw Revert("zero price or liquidity");
    return zero_for_one
               ? get_next_sqrt_price_from_amount1_rounding_down(sqrt_px96, liquidity, amount_out, false)
               : get_next_sqrt_price_from_amount0_rounding_up(sqrt_px96, liquidity, amount_out, false);
}

U256 get_amount0_delta(U256 sqrt_a, U256 sqrt_b, u128 liquidity, bool round_up) {
    if (sqrt_a > sqrt_b) std::swap(sqrt_a, sqrt_b);
    if (sqrt_a.is_zero()) throw Revert("zero price");
    const U256 numerator1 = U256::from_u128(liquidity) << 96;
    const U256 numerator2 = sqrt_b - sqrt_a;
    return round_up ? div_up(mul_div_up(numerator1, numerator2, sqrt_b), sqrt_a)
                    : mul_div(numerator1, numerator2, sqrt_b) / sqrt_a;
}

U256 get_amount1_delta(U256 sqrt_a, U256 sqrt_b, u128 liquidity, bool round_up) {
    if (sqrt_a > sqrt_b) std::swap(sqrt_a, sqrt_b);
    const U256 liq = U256::from_u128(liquidity);
    return round_up ? mul_div_up(liq, sqrt_b - sqrt_a, kQ96) : mul_div(liq, sqrt_b - sqrt_a, kQ96);
}

// ------------------------------------------------------------------ SwapMath

SwapStep compute_swap_step(const U256& sqrt_current, const U256& sqrt_target, u128 liquidity,
                           const AmountSpecified& remaining, std::uint32_t fee_pips) {
    SwapStep s;
    const bool zero_for_one = sqrt_current >= sqrt_target;
    const bool exact_in = remaining.exact_in;

    if (exact_in) {
        const U256 remaining_less_fee =
            mul_div(remaining.magnitude, U256{kFeeDen - fee_pips}, U256{kFeeDen});
        s.amount_in = zero_for_one ? get_amount0_delta(sqrt_target, sqrt_current, liquidity, true)
                                   : get_amount1_delta(sqrt_current, sqrt_target, liquidity, true);
        s.sqrt_price_next = remaining_less_fee >= s.amount_in
                                ? sqrt_target
                                : get_next_sqrt_price_from_input(sqrt_current, liquidity,
                                                                 remaining_less_fee, zero_for_one);
    } else {
        s.amount_out = zero_for_one ? get_amount1_delta(sqrt_target, sqrt_current, liquidity, false)
                                    : get_amount0_delta(sqrt_current, sqrt_target, liquidity, false);
        s.sqrt_price_next = remaining.magnitude >= s.amount_out
                                ? sqrt_target
                                : get_next_sqrt_price_from_output(sqrt_current, liquidity,
                                                                  remaining.magnitude, zero_for_one);
    }

    const bool max = sqrt_target == s.sqrt_price_next;
    if (zero_for_one) {
        if (!(max && exact_in))
            s.amount_in = get_amount0_delta(s.sqrt_price_next, sqrt_current, liquidity, true);
        if (!(max && !exact_in))
            s.amount_out = get_amount1_delta(s.sqrt_price_next, sqrt_current, liquidity, false);
    } else {
        if (!(max && exact_in))
            s.amount_in = get_amount1_delta(sqrt_current, s.sqrt_price_next, liquidity, true);
        if (!(max && !exact_in))
            s.amount_out = get_amount0_delta(sqrt_current, s.sqrt_price_next, liquidity, false);
    }

    // Cap the output amount to not exceed the remaining output amount.
    if (!exact_in && s.amount_out > remaining.magnitude) s.amount_out = remaining.magnitude;

    if (exact_in && s.sqrt_price_next != sqrt_target) {
        // Didn't reach the target, so take the remainder of the input as fee.
        s.fee_amount = remaining.magnitude - s.amount_in;
    } else {
        s.fee_amount = mul_div_up(s.amount_in, U256{fee_pips}, U256{kFeeDen - fee_pips});
    }
    return s;
}

// --------------------------------------------------------- LiquidityAmounts

namespace {
u128 to_u128_checked(const U256& x) {
    if (!x.fits_u128()) throw Revert("SafeCast: uint128 overflow");
    return x.as_u128();
}
u128 liquidity_for_amount0(U256 sa, U256 sb, const U256& amount0) {
    if (sa > sb) std::swap(sa, sb);
    const U256 intermediate = mul_div(sa, sb, kQ96);
    return to_u128_checked(mul_div(amount0, intermediate, sb - sa));
}
u128 liquidity_for_amount1(U256 sa, U256 sb, const U256& amount1) {
    if (sa > sb) std::swap(sa, sb);
    return to_u128_checked(mul_div(amount1, kQ96, sb - sa));
}
}  // namespace

u128 get_liquidity_for_amounts(const U256& sqrt_current, U256 sqrt_a, U256 sqrt_b,
                               const U256& amount0, const U256& amount1) {
    if (sqrt_a > sqrt_b) std::swap(sqrt_a, sqrt_b);
    if (sqrt_current <= sqrt_a) return liquidity_for_amount0(sqrt_a, sqrt_b, amount0);
    if (sqrt_current < sqrt_b) {
        const u128 l0 = liquidity_for_amount0(sqrt_current, sqrt_b, amount0);
        const u128 l1 = liquidity_for_amount1(sqrt_a, sqrt_current, amount1);
        return l0 < l1 ? l0 : l1;
    }
    return liquidity_for_amount1(sqrt_a, sqrt_b, amount1);
}

Amounts get_amounts_for_liquidity(const U256& sqrt_current, U256 sqrt_a, U256 sqrt_b,
                                  u128 liquidity) {
    if (sqrt_a > sqrt_b) std::swap(sqrt_a, sqrt_b);
    Amounts a;
    if (sqrt_current <= sqrt_a) {
        a.amount0 = get_amount0_delta(sqrt_a, sqrt_b, liquidity, false);
    } else if (sqrt_current < sqrt_b) {
        a.amount0 = get_amount0_delta(sqrt_current, sqrt_b, liquidity, false);
        a.amount1 = get_amount1_delta(sqrt_a, sqrt_current, liquidity, false);
    } else {
        a.amount1 = get_amount1_delta(sqrt_a, sqrt_b, liquidity, false);
    }
    return a;
}

u128 add_delta(u128 x, i128 y) {
    if (y < 0) {
        const u128 d = static_cast<u128>(-y);
        if (d > x) throw Revert("LS");
        return x - d;
    }
    const u128 z = x + static_cast<u128>(y);
    if (z < x) throw Revert("LA");
    return z;
}

// ------------------------------------------------------------- price helpers

U256 sqrt_price_x96_from_price(long double price, int decimals0, int decimals1) {
    const long double raw = price * std::pow(10.0L, decimals1 - decimals0);
    return U256::from_long_double(std::sqrt(raw) * 79228162514264337593543950336.0L);
}

long double price_from_sqrt_price_x96(const U256& sqrt_price_x96, int decimals0, int decimals1) {
    const long double r = sqrt_price_x96.to_long_double() / 79228162514264337593543950336.0L;
    return r * r * std::pow(10.0L, decimals0 - decimals1);
}

long double price_at_tick(int tick, int decimals0, int decimals1) {
    return std::pow(1.0001L, tick) * std::pow(10.0L, decimals0 - decimals1);
}

int floor_to_spacing(int tick, int spacing) {
    int c = tick / spacing;
    if (tick < 0 && tick % spacing != 0) --c;
    return c * spacing;
}

}  // namespace tidepool::amm
