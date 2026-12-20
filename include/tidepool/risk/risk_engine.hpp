// SPDX-License-Identifier: MIT
// Pre-trade risk controls and a latching kill switch. Every order from every strategy
// passes through check() before it may be sent; nothing bypasses it.
//
// A tripped kill switch puts the book in reduce-only mode: orders that add risk are
// rejected, but hedges that strictly shrink |net exposure| still pass, so a trip never
// freezes a position half-hedged. It latches until an operator resets it.
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace tidepool::risk {

enum class Venue : std::uint8_t { Dex, Cex };

enum class Reject : std::uint8_t {
    None = 0,
    KillSwitch,
    MaxNotional,
    MaxDelta,
    PriceBand,
    GasPrice,
    RateLimit,
    Count_
};
std::string_view to_string(Reject r);

struct RiskLimits {
    double max_order_notional = 250'000;  // USDC per order
    double max_abs_delta = 60.0;          // ETH net exposure after the order
    double max_deviation_bps = 150.0;     // limit price vs reference (fair) price
    double max_gas_gwei = 150.0;
    int max_orders_per_block = 8;
    double max_daily_loss = 50'000;       // USDC from the day's high-water mark -> kill switch
    double max_drawdown = 100'000;        // USDC from the all-time high-water mark -> kill switch
};

struct OrderIntent {
    Venue venue = Venue::Dex;
    double notional = 0.0;          // USDC
    double limit_price = 0.0;       // worst acceptable price (0 = market)
    double reference_price = 0.0;   // independent fair value (CEX mid)
    double delta_after = 0.0;       // projected net ETH exposure if fully filled
    double gas_price_gwei = 0.0;    // DEX only
    bool reduces_risk = false;      // hedges/unwinds may pass the delta check
    double delta_before = 0.0;      // net exposure now (used by reduce-only mode)
};

struct Decision {
    bool accepted;
    Reject reason;
};

class RiskEngine {
public:
    explicit RiskEngine(RiskLimits limits = {}) : lim_(limits) {}

    Decision check(const OrderIntent& o);
    /// Called once per block; resets per-block counters.
    void on_block(std::uint64_t block) {
        if (block != block_) {
            block_ = block;
            orders_this_block_ = 0;
        }
    }
    /// Mark-to-market P&L update; trips the kill switch on loss limits.
    void on_pnl(double total_pnl, bool new_day);
    void kill(std::string_view why);
    void reset_kill_switch() { killed_ = false; }  // manual, deliberate operator action
    bool killed() const { return killed_; }
    std::string_view kill_reason() const { return kill_reason_; }

    const RiskLimits& limits() const { return lim_; }
    std::uint64_t accepted() const { return accepted_; }
    std::uint64_t rejected(Reject r) const { return rejects_[static_cast<std::size_t>(r)]; }
    std::uint64_t rejected_total() const;

private:
    Decision reject(Reject r) {
        ++rejects_[static_cast<std::size_t>(r)];
        return {false, r};
    }
    RiskLimits lim_;
    bool killed_ = false;
    std::string_view kill_reason_;
    std::uint64_t block_ = ~0ULL;
    int orders_this_block_ = 0;
    double hwm_ = 0.0, day_hwm_ = 0.0;
    bool have_pnl_ = false;
    std::uint64_t accepted_ = 0;
    std::array<std::uint64_t, static_cast<std::size_t>(Reject::Count_)> rejects_{};
};

}  // namespace tidepool::risk
