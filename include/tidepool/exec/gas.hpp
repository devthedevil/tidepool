// SPDX-License-Identifier: MIT
// EIP-1559 gas model: a mean-reverting base fee and per-operation gas usage, converted
// into quote-token (USDC) cost at the current ETH price.
#pragma once

#include <algorithm>
#include <cmath>

#include "tidepool/sim/rng.hpp"

namespace tidepool::exec {

struct GasUsage {
    // Typical gas used by each operation on mainnet (order-of-magnitude, rounded).
    double swap = 130'000;
    double swap_multi_tick = 180'000;
    double mint_new_position = 350'000;
    double burn_and_collect = 220'000;
    double revert = 45'000;  // a failed swap still burns gas up to the revert
};

struct GasParams {
    double base_fee_gwei = 12.0;   // long-run mean
    double vol = 0.08;             // per-block log volatility of the base fee
    double reversion = 0.02;       // per-block pull back to the mean
    double priority_fee_gwei = 0.5;
    double l2_discount = 1.0;      // set to e.g. 0.02 to model an L2
};

class GasModel {
public:
    explicit GasModel(GasParams p = {}, GasUsage u = {}) : p_(p), u_(u), base_(p.base_fee_gwei) {}

    void on_block(sim::Rng& rng) {
        const double x = std::log(base_) + p_.reversion * (std::log(p_.base_fee_gwei) - std::log(base_)) +
                         p_.vol * rng.normal();
        base_ = std::clamp(std::exp(x), 1.0, 500.0);
    }
    double base_fee_gwei() const { return base_; }
    double gas_price_gwei(double extra_priority = 0.0) const {
        return base_ + p_.priority_fee_gwei + extra_priority;
    }
    /// Cost in quote units (USDC) of `gas_units` at `eth_price`.
    double cost_quote(double gas_units, double eth_price, double extra_priority_gwei = 0.0) const {
        return gas_units * gas_price_gwei(extra_priority_gwei) * 1e-9 * eth_price * p_.l2_discount;
    }
    const GasUsage& usage() const { return u_; }

private:
    GasParams p_;
    GasUsage u_;
    double base_;
};

}  // namespace tidepool::exec
