// SPDX-License-Identifier: MIT
// Delta hedging on a perpetual swap. An LP position is short gamma and its token0
// holdings change as price moves; the hedger keeps net token0 exposure inside a band
// by trading the perp, paying taker fees, crossing the spread and accruing funding.
#pragma once

#include <algorithm>
#include <cmath>

#include "tidepool/risk/risk_engine.hpp"
#include "tidepool/sim/market.hpp"

namespace tidepool::risk {

struct HedgeParams {
    bool enabled = true;
    double hedge_ratio = 1.0;    // 1 = fully delta-neutral
    double band = 1.5;           // token0 units of residual exposure tolerated before trading
    double taker_fee_bps = 2.0;
    double latency_ms = 3.0;     // decision -> fill; the market moves meanwhile
};

class PerpHedger {
public:
    explicit PerpHedger(HedgeParams p = {}) : p_(p) {}

    /// Trades the perp so that exposure + position stays within the band. Returns qty traded.
    double rebalance(double exposure, sim::CexMarket& mkt, RiskEngine& risk) {
        if (!p_.enabled) return 0.0;
        const double residual = p_.hedge_ratio * exposure + position_;
        if (std::fabs(residual) <= p_.band) return 0.0;
        const double mid = mkt.mid();
        // Work large hedges as child orders that fit under the per-order risk limit; the
        // rest is picked up on following blocks (a simple TWAP).
        const double clip = 0.95 * risk.limits().max_order_notional / mid;
        const double qty = std::clamp(-residual, -clip, clip);  // + buy, - sell
        const Decision d = risk.check({Venue::Cex, std::fabs(qty) * mid, 0.0, mid,
                                       exposure + position_ + qty, 0.0, /*reduces_risk=*/true,
                                       /*delta_before=*/exposure + position_});
        if (!d.accepted) return 0.0;

        const sim::CexBook book = mkt.book();
        const double moved = mkt.peek_ahead(p_.latency_ms / 1000.0) / mid;  // drift while in flight
        double value;
        if (qty > 0) value = book.buy(qty).first * moved;
        else value = book.sell(-qty).first * moved;
        const double fee = value * p_.taker_fee_bps * 1e-4;
        cash_ -= qty > 0 ? value : -value;
        cash_ -= fee;
        fees_paid_ += fee;
        slippage_paid_ += qty > 0 ? value - qty * mid : -qty * mid - value;
        position_ += qty;
        ++trades_;
        return qty;
    }

    /// Longs pay shorts `rate` (annualised) on notional.
    void accrue_funding(double dt_seconds, double mid, double rate_annual) {
        const double f = position_ * mid * rate_annual * dt_seconds / (365.0 * 86400.0);
        cash_ -= f;
        funding_paid_ += f;
    }

    double mtm(double mid) const { return cash_ + position_ * mid; }
    double position() const { return position_; }
    double fees_paid() const { return fees_paid_; }
    double slippage_paid() const { return slippage_paid_; }
    double funding_paid() const { return funding_paid_; }
    int trades() const { return trades_; }
    const HedgeParams& params() const { return p_; }

private:
    HedgeParams p_;
    double position_ = 0.0, cash_ = 0.0;
    double fees_paid_ = 0.0, slippage_paid_ = 0.0, funding_paid_ = 0.0;
    int trades_ = 0;
};

}  // namespace tidepool::risk
