// SPDX-License-Identifier: MIT
// Concentrated-liquidity range management.
//
// Range width: either static, or volatility-scaled: half-width = k * sigma * sqrt(horizon),
// with sigma an EWMA of CEX log returns. Narrow ranges earn more fees per dollar but
// leave range (and need rebalancing) more often; scaling with volatility keeps the
// expected time-in-range roughly constant across regimes.
//
// Re-centring: when price leaves the range, or drifts beyond `recenter_trigger` of the
// half-width from the centre, subject to a minimum interval (hysteresis against churn
// and gas burn).
//
// Inventory skew: the new range is shifted against the unhedged inventory, so a book
// that is long token0 places liquidity lower and sells token0 into the rebalance.
#pragma once

#include <cmath>
#include <optional>

#include "tidepool/amm/position_manager.hpp"

namespace tidepool::strategy {

struct RangeParams {
    enum class Mode { Static, VolAdaptive };
    Mode mode = Mode::VolAdaptive;
    int static_half_width_ticks = 400;  // ~4% each side
    double width_sigmas = 2.5;
    double horizon_hours = 8.0;
    int min_half_width_ticks = 60;
    int max_half_width_ticks = 4000;
    double recenter_trigger = 0.9;   // 1.0 = only when out of range
    int min_blocks_between = 50;     // ~10 minutes at 12s blocks
    double regime_change_ratio = 2.0;  // re-size if target width differs by this factor
    double skew_coeff = 0.0;         // fraction of half-width per unit normalised inventory
    double skew_inventory_ref = 100; // token0 units that count as "fully skewed"
    double ewma_lambda = 0.999;      // per-block variance decay (half-life ~2.3h at 12s blocks)
};

struct RangeTarget {
    int lower = 0, upper = 0;
};

class VolEstimator {
public:
    VolEstimator(double lambda, double initial_sigma) : lambda_(lambda), var_(initial_sigma * initial_sigma) {}
    void update(double log_ret) { var_ = lambda_ * var_ + (1.0 - lambda_) * log_ret * log_ret; }
    double sigma() const { return std::sqrt(var_); }

private:
    double lambda_, var_;
};

class LiquidityManager {
public:
    LiquidityManager(amm::Pool& pool, RangeParams p, double block_seconds,
                     double initial_sigma_per_block, std::uint64_t id_base = 1'000'000);

    // ---- wallet ----
    void deposit(const U256& a0, const U256& a1) {
        idle0_ += a0;
        idle1_ += a1;
    }
    const U256& idle0() const { return idle0_; }
    const U256& idle1() const { return idle1_; }

    /// Feed the reference (CEX) price once per block.
    void on_price(double mid);

    // ---- decisions ----
    RangeTarget target_range(double unhedged_inventory) const;
    std::optional<RangeTarget> wants_rebalance(std::uint64_t block, double unhedged_inventory) const;

    // ---- execution steps (the caller routes the swap, so MEV handling stays in one place) ----
    /// Burn and collect the active position into the wallet. Returns principal and fees separately.
    struct CloseResult {
        amm::Amounts principal, fees;
    };
    CloseResult close();
    /// The swap that brings the wallet to the token ratio the target range needs, if any.
    std::optional<amm::SwapParams> ratio_swap(const RangeTarget& t) const;
    /// Apply an executed swap to the wallet.
    void apply_swap(const amm::SwapParams& p, const amm::SwapResult& r);
    /// Mint the largest position the wallet supports in `t`. Returns false (and mints
    /// nothing) if the wallet cannot fund any liquidity in that range yet, e.g. while a
    /// large ratio swap is still being worked in child orders.
    bool open(const RangeTarget& t, std::uint64_t block);

    // ---- views ----
    bool has_position() const { return token_id_ != 0; }
    RangeTarget current() const { return current_; }
    bool in_range() const;
    amm::Amounts principal() const;
    amm::Amounts uncollected_fees() const;
    int half_width_ticks() const;
    double sigma_per_block() const { return vol_.sigma(); }
    int rebalances() const { return rebalances_; }

private:
    amm::Pool& pool_;
    amm::PositionManager pm_;
    RangeParams p_;
    double block_seconds_;
    VolEstimator vol_;
    double last_mid_ = 0.0;
    U256 idle0_, idle1_;
    std::uint64_t token_id_ = 0;
    RangeTarget current_{};
    std::uint64_t last_rebalance_block_ = 0;
    int rebalances_ = 0;
};

}  // namespace tidepool::strategy
