// SPDX-License-Identifier: MIT
// Example Uniswap v4-style hook: a dynamic LP fee that rises with realised volatility.
// When the market is moving fast, informed (arbitrage) flow dominates and LPs lose to
// LVR; charging more in those periods shifts some of that loss back to the arbitrageur.
#pragma once

#include <algorithm>
#include <cmath>

#include "tidepool/amm/pool.hpp"

namespace tidepool::amm {

class VolatilityFeeHook : public Hooks {
public:
    struct Params {
        std::uint32_t base_fee_pips = 500;   // 0.05% in calm markets
        std::uint32_t max_fee_pips = 10000;  // 1.00% cap
        double vol_ref_per_block = 0.0015;   // log move per block that doubles the fee
        double ewma_lambda = 0.94;
    };
    explicit VolatilityFeeHook(Params p) : p_(p) {}

    std::optional<std::uint32_t> before_swap(const Pool&, const SwapParams&) override {
        const double vol = std::sqrt(var_);
        const double scale = 1.0 + vol / p_.vol_ref_per_block;
        const double fee = std::min<double>(p_.max_fee_pips, p_.base_fee_pips * scale);
        return static_cast<std::uint32_t>(fee);
    }
    void after_swap(const Pool& pool, const SwapParams&, const SwapResult&) override {
        // Track the pool's own price moves (no oracle dependency).
        const double logp = std::log(static_cast<double>(pool.sqrt_price().to_long_double())) * 2.0;
        if (have_last_) {
            const double r = logp - last_logp_;
            var_ = p_.ewma_lambda * var_ + (1.0 - p_.ewma_lambda) * r * r;
        }
        last_logp_ = logp;
        have_last_ = true;
    }
    double vol_estimate() const { return std::sqrt(var_); }

private:
    Params p_;
    double var_ = 0.0;
    double last_logp_ = 0.0;
    bool have_last_ = false;
};

}  // namespace tidepool::amm
