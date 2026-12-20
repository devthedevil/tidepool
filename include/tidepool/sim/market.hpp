// SPDX-License-Identifier: MIT
// Synthetic centralised-exchange market: a jump-diffusion mid price and an L2 book
// around it, plus a perpetual-swap funding rate. Stands in for a CEX market-data feed.
#pragma once

#include <vector>

#include "tidepool/sim/rng.hpp"

namespace tidepool::sim {

struct BookLevel {
    double price;
    double size;  // base units (ETH)
};

/// Top-N levels each side. bids descending, asks ascending.
struct CexBook {
    std::vector<BookLevel> bids, asks;
    double mid() const { return 0.5 * (bids.front().price + asks.front().price); }
    double best_bid() const { return bids.front().price; }
    double best_ask() const { return asks.front().price; }
    /// Quote proceeds of selling `qty` base into the bids. Returns {quote received, qty filled}.
    std::pair<double, double> sell(double qty) const;
    /// Quote cost of buying `qty` base from the asks. Returns {quote paid, qty filled}.
    std::pair<double, double> buy(double qty) const;
};

struct MarketParams {
    double initial_price = 3000.0;
    double annual_vol = 0.65;          // ETH-like
    double annual_drift = 0.0;
    double jump_intensity_per_day = 2.0;
    double jump_sigma = 0.012;         // log-size of a jump
    double half_spread_bps = 0.5;
    int levels = 10;
    double level_size = 5.0;           // ETH per level at the touch
    double level_growth = 1.35;        // deeper levels hold more size
    double level_step_bps = 1.0;
    double funding_rate_annual = 0.08; // paid by longs to shorts when positive
};

class CexMarket {
public:
    CexMarket(MarketParams p, std::uint64_t seed);

    /// Advance the mid by dt seconds.
    void step(double dt_seconds);
    double mid() const { return mid_; }
    double time() const { return t_; }
    CexBook book() const;
    const MarketParams& params() const { return p_; }
    /// Mid price `dt` seconds ahead along an independent Brownian increment (used to model
    /// how far the market moves while a hedge order is in flight). Does not advance state.
    double peek_ahead(double dt_seconds);

private:
    MarketParams p_;
    Rng rng_;
    Rng latency_rng_;
    double mid_;
    double t_ = 0.0;
};

}  // namespace tidepool::sim
