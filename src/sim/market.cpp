// SPDX-License-Identifier: MIT
#include "tidepool/sim/market.hpp"

#include <algorithm>
#include <cmath>

namespace tidepool::sim {

namespace {
constexpr double kSecondsPerYear = 365.0 * 24 * 3600;
}

std::pair<double, double> CexBook::sell(double qty) const {
    double got = 0.0, filled = 0.0;
    for (const auto& l : bids) {
        const double take = std::min(qty - filled, l.size);
        got += take * l.price;
        filled += take;
        if (filled >= qty) break;
    }
    return {got, filled};
}

std::pair<double, double> CexBook::buy(double qty) const {
    double paid = 0.0, filled = 0.0;
    for (const auto& l : asks) {
        const double take = std::min(qty - filled, l.size);
        paid += take * l.price;
        filled += take;
        if (filled >= qty) break;
    }
    return {paid, filled};
}

CexMarket::CexMarket(MarketParams p, std::uint64_t seed)
    : p_(p), rng_(seed), latency_rng_(seed ^ 0x5eed5eed5eedULL), mid_(p.initial_price) {}

void CexMarket::step(double dt) {
    const double sigma = p_.annual_vol * std::sqrt(dt / kSecondsPerYear);
    const double mu = (p_.annual_drift - 0.5 * p_.annual_vol * p_.annual_vol) * dt / kSecondsPerYear;
    double log_ret = mu + sigma * rng_.normal();
    const double jump_p = p_.jump_intensity_per_day * dt / 86400.0;
    if (rng_.bernoulli(jump_p)) log_ret += rng_.normal(0.0, p_.jump_sigma);
    mid_ *= std::exp(log_ret);
    t_ += dt;
}

double CexMarket::peek_ahead(double dt) {
    const double sigma = p_.annual_vol * std::sqrt(dt / kSecondsPerYear);
    return mid_ * std::exp(sigma * latency_rng_.normal());
}

CexBook CexMarket::book() const {
    CexBook b;
    b.bids.reserve(static_cast<std::size_t>(p_.levels));
    b.asks.reserve(static_cast<std::size_t>(p_.levels));
    const double hs = p_.half_spread_bps * 1e-4;
    double size = p_.level_size;
    for (int i = 0; i < p_.levels; ++i) {
        const double off = hs + i * p_.level_step_bps * 1e-4;
        b.bids.push_back({mid_ * (1.0 - off), size});
        b.asks.push_back({mid_ * (1.0 + off), size});
        size *= p_.level_growth;
    }
    return b;
}

}  // namespace tidepool::sim
