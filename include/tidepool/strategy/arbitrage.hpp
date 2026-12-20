// SPDX-License-Identifier: MIT
// CEX/DEX arbitrage: price a CEX order book against an AMM pool and size the trade.
//
// Direction is set by where the pool sits relative to the CEX touch, net of both fees:
//   pool cheap  (P_dex / (1 - f_lp) < bid * (1 - f_cex)): buy token0 on the DEX, sell on CEX
//   pool rich   (P_dex * (1 - f_lp) > ask * (1 + f_cex)): sell token0 on the DEX, buy on CEX
// The marginal-price condition gives the furthest the pool can profitably be pushed
// (an exact quote with that price limit bounds the size); profit inside that bound is
// maximised by golden-section search over exact pool quotes and a full book walk.
#pragma once

#include <optional>

#include "tidepool/amm/pool.hpp"
#include "tidepool/sim/market.hpp"

namespace tidepool::strategy {

struct ArbParams {
    double cex_taker_fee_bps = 2.0;
    double min_profit_usd = 10.0;
    double max_notional_usd = 2'000'000;
    int search_iters = 32;
};

struct ArbQuote {
    bool zero_for_one = false;  // true: sell token0 on DEX, buy it back on CEX
    U256 amount_in;             // exact DEX input (raw)
    U256 amount_out;            // quoted DEX output (raw)
    U256 sqrt_price_after;
    double base_qty = 0.0;      // token0 (ETH) moved through both legs
    double dex_quote_usd = 0.0; // token1 paid (buy) or received (sell) on the DEX
    double cex_quote_usd = 0.0; // token1 received (sell) or paid (buy) on the CEX
    double cex_fee_usd = 0.0;
    double gas_usd = 0.0;
    double gross_usd = 0.0;     // before CEX fee and gas; the LP fee is already inside the quote
    double net_usd = 0.0;
    double edge_bps = 0.0;      // net / notional
};

class Arbitrageur {
public:
    explicit Arbitrageur(ArbParams p = {}) : p_(p) {}

    /// Best opportunity, if any clears min_profit_usd after gas and fees.
    std::optional<ArbQuote> find(const amm::Pool& pool, const sim::CexBook& book, double gas_usd) const;
    /// Profit breakdown for a specific size and direction (exact pool quote).
    ArbQuote evaluate(const amm::Pool& pool, const sim::CexBook& book, bool zero_for_one,
                      const U256& amount_in, double gas_usd) const;
    /// Mispricing of the pool vs the CEX mid, in bps (positive: pool rich).
    static double mispricing_bps(const amm::Pool& pool, double cex_mid);
    const ArbParams& params() const { return p_; }

private:
    ArbParams p_;
};

}  // namespace tidepool::strategy
