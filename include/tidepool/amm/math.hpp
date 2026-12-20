// SPDX-License-Identifier: MIT
// Bit-exact ports of the Uniswap v3 core math libraries (also used unchanged by v4):
// TickMath, SqrtPriceMath, SwapMath and LiquidityAmounts. Every rounding direction
// matches the Solidity source, so a simulated swap moves the same number of wei as
// the on-chain pool would.
#pragma once

#include <cstdint>

#include "tidepool/core/u256.hpp"

namespace tidepool::amm {

// ---------------------------------------------------------------- TickMath
inline constexpr int kMinTick = -887272;
inline constexpr int kMaxTick = 887272;
inline const U256 kMinSqrtRatio{4295128739ULL};
inline const U256 kMaxSqrtRatio =
    U256::from_limbs(0x5d951d5263988d26ULL, 0xefd1fc6a50648849ULL, 0xfffd8963ULL, 0);

/// sqrt(1.0001^tick) * 2^96, rounded up. Reverts if |tick| > kMaxTick.
U256 get_sqrt_ratio_at_tick(int tick);
/// Greatest tick such that get_sqrt_ratio_at_tick(tick) <= sqrt_price_x96.
/// Requires kMinSqrtRatio <= sqrt_price_x96 < kMaxSqrtRatio.
int get_tick_at_sqrt_ratio(const U256& sqrt_price_x96);

// ----------------------------------------------------------- SqrtPriceMath
U256 get_next_sqrt_price_from_amount0_rounding_up(const U256& sqrt_px96, u128 liquidity,
                                                  const U256& amount, bool add);
U256 get_next_sqrt_price_from_amount1_rounding_down(const U256& sqrt_px96, u128 liquidity,
                                                    const U256& amount, bool add);
U256 get_next_sqrt_price_from_input(const U256& sqrt_px96, u128 liquidity, const U256& amount_in,
                                    bool zero_for_one);
U256 get_next_sqrt_price_from_output(const U256& sqrt_px96, u128 liquidity,
                                     const U256& amount_out, bool zero_for_one);
/// amount0 = L * (sqrtB - sqrtA) / (sqrtA * sqrtB), price arguments in any order.
U256 get_amount0_delta(U256 sqrt_a, U256 sqrt_b, u128 liquidity, bool round_up);
/// amount1 = L * (sqrtB - sqrtA).
U256 get_amount1_delta(U256 sqrt_a, U256 sqrt_b, u128 liquidity, bool round_up);

// ---------------------------------------------------------------- SwapMath
/// Fees are in hundredths of a basis point ("pips"): 3000 = 0.30%.
inline constexpr std::uint32_t kFeeDenominator = 1'000'000;

/// The signed `amountRemaining` from Solidity: exact_in = (amountRemaining >= 0).
struct AmountSpecified {
    U256 magnitude;
    bool exact_in;
};

struct SwapStep {
    U256 sqrt_price_next;
    U256 amount_in;   // excludes fee
    U256 amount_out;
    U256 fee_amount;
};

SwapStep compute_swap_step(const U256& sqrt_current, const U256& sqrt_target, u128 liquidity,
                           const AmountSpecified& remaining, std::uint32_t fee_pips);

// ------------------------------------------------------- LiquidityAmounts
/// Max liquidity mintable from (amount0, amount1) for the range [sqrt_a, sqrt_b]
/// at the current price (periphery LiquidityAmounts.getLiquidityForAmounts).
u128 get_liquidity_for_amounts(const U256& sqrt_current, U256 sqrt_a, U256 sqrt_b,
                               const U256& amount0, const U256& amount1);
struct Amounts {
    U256 amount0, amount1;
};
/// Token amounts represented by `liquidity` in [sqrt_a, sqrt_b], rounded down.
Amounts get_amounts_for_liquidity(const U256& sqrt_current, U256 sqrt_a, U256 sqrt_b,
                                  u128 liquidity);

/// LiquidityMath.addDelta: x + y with Solidity overflow/underflow checks.
u128 add_delta(u128 x, i128 y);

// ---------------------------------------------------------- price helpers
/// Human price (token1 per token0, decimal-adjusted) <-> sqrtPriceX96.
U256 sqrt_price_x96_from_price(long double price, int decimals0, int decimals1);
long double price_from_sqrt_price_x96(const U256& sqrt_price_x96, int decimals0, int decimals1);
/// Human price at a tick.
long double price_at_tick(int tick, int decimals0, int decimals1);
/// Nearest usable tick (multiple of spacing) at or below `tick`.
int floor_to_spacing(int tick, int spacing);

}  // namespace tidepool::amm
