// SPDX-License-Identifier: MIT
#include "tidepool/risk/risk_engine.hpp"

#include <algorithm>
#include <cmath>

namespace tidepool::risk {

std::string_view to_string(Reject r) {
    switch (r) {
        case Reject::None: return "none";
        case Reject::KillSwitch: return "kill_switch";
        case Reject::MaxNotional: return "max_notional";
        case Reject::MaxDelta: return "max_delta";
        case Reject::PriceBand: return "price_band";
        case Reject::GasPrice: return "gas_price";
        case Reject::RateLimit: return "rate_limit";
        case Reject::Count_: break;
    }
    return "?";
}

Decision RiskEngine::check(const OrderIntent& o) {
    // Kill switch first: reduce-only. Only hedges that strictly shrink exposure get through.
    if (killed_ && !(o.reduces_risk && std::fabs(o.delta_after) < std::fabs(o.delta_before)))
        return reject(Reject::KillSwitch);
    if (orders_this_block_ >= lim_.max_orders_per_block) return reject(Reject::RateLimit);
    if (o.notional > lim_.max_order_notional) return reject(Reject::MaxNotional);
    if (!o.reduces_risk && std::fabs(o.delta_after) > lim_.max_abs_delta) return reject(Reject::MaxDelta);
    if (o.limit_price > 0.0 && o.reference_price > 0.0) {
        const double dev = std::fabs(o.limit_price / o.reference_price - 1.0) * 1e4;
        if (dev > lim_.max_deviation_bps) return reject(Reject::PriceBand);
    }
    if (o.venue == Venue::Dex && o.gas_price_gwei > lim_.max_gas_gwei) return reject(Reject::GasPrice);
    ++orders_this_block_;
    ++accepted_;
    return {true, Reject::None};
}

void RiskEngine::on_pnl(double pnl, bool new_day) {
    if (!have_pnl_) {
        hwm_ = day_hwm_ = pnl;
        have_pnl_ = true;
    }
    if (new_day) day_hwm_ = pnl;
    hwm_ = std::max(hwm_, pnl);
    day_hwm_ = std::max(day_hwm_, pnl);
    if (day_hwm_ - pnl > lim_.max_daily_loss) kill("daily loss limit");
    else if (hwm_ - pnl > lim_.max_drawdown) kill("max drawdown");
}

void RiskEngine::kill(std::string_view why) {
    if (!killed_) kill_reason_ = why;
    killed_ = true;
}

std::uint64_t RiskEngine::rejected_total() const {
    std::uint64_t s = 0;
    for (auto v : rejects_) s += v;
    return s;
}

}  // namespace tidepool::risk
