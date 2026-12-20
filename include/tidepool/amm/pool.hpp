// SPDX-License-Identifier: MIT
// Concentrated-liquidity pool simulator: a faithful model of UniswapV3Pool's
// mint / burn / collect / swap state machine (minus oracle and protocol fees),
// with v4-style hooks so a dynamic-fee policy can be plugged in.
//
// Initialised ticks live in an ordered map instead of a bitmap, but the swap loop
// reproduces nextInitializedTickWithinOneWord's 256-tick word boundaries, so the
// sequence of swap steps (and therefore every rounding) matches the contract.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <tuple>

#include "tidepool/amm/math.hpp"

namespace tidepool::amm {

struct TickInfo {
    u128 liquidity_gross = 0;
    i128 liquidity_net = 0;
    U256 fee_growth_outside0;  // Q128.128, wraps like Solidity
    U256 fee_growth_outside1;
};

struct PositionInfo {
    u128 liquidity = 0;
    U256 fee_growth_inside0_last;
    U256 fee_growth_inside1_last;
    U256 tokens_owed0;
    U256 tokens_owed1;
};

struct PoolConfig {
    std::uint32_t fee_pips = 3000;  // 0.30%
    int tick_spacing = 60;
    int decimals0 = 18;
    int decimals1 = 6;
};

struct SwapParams {
    bool zero_for_one = true;
    AmountSpecified amount{};
    std::optional<U256> sqrt_price_limit;  // defaults to the protocol bound in the swap direction
};

struct SwapResult {
    U256 amount_in;   // total paid in, including fee
    U256 amount_out;
    U256 fee_paid;
    U256 sqrt_price_before, sqrt_price_after;
    int tick_before = 0, tick_after = 0;
    int ticks_crossed = 0;
    int steps = 0;
    std::uint32_t fee_pips = 0;
};

class Pool;

/// Uniswap v4-style hook points. before_swap may override the LP fee (dynamic fees).
class Hooks {
public:
    virtual ~Hooks() = default;
    virtual std::optional<std::uint32_t> before_swap(const Pool&, const SwapParams&) { return {}; }
    virtual void after_swap(const Pool&, const SwapParams&, const SwapResult&) {}
};

class Pool {
public:
    using Owner = std::uint64_t;

    Pool(PoolConfig cfg, const U256& sqrt_price_x96);

    // ---- state ----
    [[nodiscard]] const PoolConfig& config() const { return cfg_; }
    [[nodiscard]] const U256& sqrt_price() const { return sqrt_price_; }
    [[nodiscard]] int tick() const { return tick_; }
    [[nodiscard]] u128 liquidity() const { return liquidity_; }
    [[nodiscard]] const U256& fee_growth_global0() const { return fee_growth_global0_; }
    [[nodiscard]] const U256& fee_growth_global1() const { return fee_growth_global1_; }
    [[nodiscard]] const U256& balance0() const { return balance0_; }
    [[nodiscard]] const U256& balance1() const { return balance1_; }
    [[nodiscard]] long double price() const;  // human price, token1 per token0
    [[nodiscard]] std::size_t initialized_ticks() const { return ticks_.size(); }
    [[nodiscard]] const std::map<int, TickInfo>& ticks() const { return ticks_; }
    [[nodiscard]] u128 max_liquidity_per_tick() const { return max_liquidity_per_tick_; }

    void set_hooks(Hooks* hooks) { hooks_ = hooks; }

    // ---- liquidity ----
    /// Adds liquidity; returns the token amounts the minter must pay (rounded up).
    Amounts mint(Owner owner, int tick_lower, int tick_upper, u128 liquidity);
    /// Removes liquidity; the amounts (rounded down) become collectable via collect().
    Amounts burn(Owner owner, int tick_lower, int tick_upper, u128 liquidity);
    /// Transfers up to (max0, max1) of the owed tokens out of the pool.
    Amounts collect(Owner owner, int tick_lower, int tick_upper, const U256& max0 = U256::max(),
                    const U256& max1 = U256::max());

    // ---- swaps ----
    SwapResult swap(const SwapParams& params);
    /// Same computation as swap() without mutating anything (the Quoter).
    [[nodiscard]] SwapResult quote(const SwapParams& params) const;

    // ---- views ----
    [[nodiscard]] const PositionInfo* position(Owner owner, int tick_lower, int tick_upper) const;
    /// Fee growth inside [lower, upper] (Tick.getFeeGrowthInside).
    [[nodiscard]] std::pair<U256, U256> fee_growth_inside(int tick_lower, int tick_upper) const;
    /// Fees earned by a position but not yet credited to tokens_owed.
    [[nodiscard]] Amounts uncollected_fees(Owner owner, int tick_lower, int tick_upper) const;
    /// Principal token amounts a position would return if burned now (rounded down).
    [[nodiscard]] Amounts position_amounts(Owner owner, int tick_lower, int tick_upper) const;
    /// Next initialised tick in one 256-tick word, as TickBitmap does: {tick, initialized}.
    [[nodiscard]] std::pair<int, bool> next_initialized_tick_within_one_word(int tick, bool lte) const;

private:
    using PosKey = std::tuple<Owner, int, int>;

    template <bool Commit>
    SwapResult swap_impl(const SwapParams& params);
    Amounts modify_position(Owner owner, int tick_lower, int tick_upper, i128 liquidity_delta,
                            Amounts* owed_out);
    bool update_tick(int tick, i128 liquidity_delta, bool upper);
    void check_ticks(int tick_lower, int tick_upper) const;

    PoolConfig cfg_;
    U256 sqrt_price_;
    int tick_ = 0;
    u128 liquidity_ = 0;
    U256 fee_growth_global0_, fee_growth_global1_;
    U256 balance0_, balance1_;
    u128 max_liquidity_per_tick_ = 0;
    std::map<int, TickInfo> ticks_;
    std::map<PosKey, PositionInfo> positions_;
    Hooks* hooks_ = nullptr;
};

}  // namespace tidepool::amm
