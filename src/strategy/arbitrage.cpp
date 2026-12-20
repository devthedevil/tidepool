// SPDX-License-Identifier: MIT
#include "tidepool/strategy/arbitrage.hpp"

#include <cmath>

#include "tidepool/core/units.hpp"

namespace tidepool::strategy {

using amm::Pool;
using amm::SwapParams;

double Arbitrageur::mispricing_bps(const Pool& pool, double cex_mid) {
    return (static_cast<double>(pool.price()) / cex_mid - 1.0) * 1e4;
}

ArbQuote Arbitrageur::evaluate(const Pool& pool, const sim::CexBook& book, bool zfo,
                               const U256& amount_in, double gas_usd) const {
    ArbQuote q;
    q.zero_for_one = zfo;
    q.amount_in = amount_in;
    q.gas_usd = gas_usd;
    const int d0 = pool.config().decimals0, d1 = pool.config().decimals1;
    if (amount_in.is_zero()) {
        q.net_usd = -gas_usd;
        return q;
    }
    amm::SwapResult r;
    try {
        r = pool.quote(SwapParams{zfo, {amount_in, true}, std::nullopt});
    } catch (const Revert&) {
        q.net_usd = -1e18;
        return q;
    }
    q.amount_out = r.amount_out;
    q.sqrt_price_after = r.sqrt_price_after;
    const double fee = p_.cex_taker_fee_bps * kBps;
    if (zfo) {
        q.base_qty = to_human(amount_in, d0);
        q.dex_quote_usd = to_human(r.amount_out, d1);
        const auto [paid, filled] = book.buy(q.base_qty);
        if (filled + 1e-12 < q.base_qty) {  // CEX book too thin to hedge
            q.net_usd = -1e18;
            return q;
        }
        q.cex_quote_usd = paid;
        q.cex_fee_usd = paid * fee;
        q.gross_usd = q.dex_quote_usd - paid;
    } else {
        q.dex_quote_usd = to_human(amount_in, d1);
        q.base_qty = to_human(r.amount_out, d0);
        const auto [got, filled] = book.sell(q.base_qty);
        if (filled + 1e-12 < q.base_qty) {
            q.net_usd = -1e18;
            return q;
        }
        q.cex_quote_usd = got;
        q.cex_fee_usd = got * fee;
        q.gross_usd = got - q.dex_quote_usd;
    }
    q.net_usd = q.gross_usd - q.cex_fee_usd - gas_usd;
    const double notional = std::max(q.dex_quote_usd, 1e-9);
    q.edge_bps = q.net_usd / notional * 1e4;
    return q;
}

std::optional<ArbQuote> Arbitrageur::find(const Pool& pool, const sim::CexBook& book,
                                          double gas_usd) const {
    const double f_lp = pool.config().fee_pips / 1e6;
    const double f_cex = p_.cex_taker_fee_bps * kBps;
    const long double p_dex = pool.price();
    const int d0 = pool.config().decimals0, d1 = pool.config().decimals1;

    bool zfo;
    long double target_price;
    if (p_dex / (1.0L - f_lp) < book.best_bid() * (1.0L - f_cex)) {
        zfo = false;  // pool cheap: buy token0 on DEX (price rises)
        target_price = book.best_bid() * (1.0L - f_cex) * (1.0L - f_lp);
    } else if (p_dex * (1.0L - f_lp) > book.best_ask() * (1.0L + f_cex)) {
        zfo = true;   // pool rich: sell token0 on DEX (price falls)
        target_price = book.best_ask() * (1.0L + f_cex) / (1.0L - f_lp);
    } else {
        return std::nullopt;  // inside the no-arbitrage band
    }

    // Size bound: the input that moves the pool exactly to the marginal break-even price.
    const U256 limit = amm::sqrt_price_x96_from_price(target_price, d0, d1);
    if (zfo ? !(limit < pool.sqrt_price()) : !(limit > pool.sqrt_price())) return std::nullopt;
    U256 ub;
    try {
        ub = pool.quote(SwapParams{zfo, {U256::pow2(120), true}, limit}).amount_in;
    } catch (const Revert&) {
        return std::nullopt;
    }
    if (ub.is_zero()) return std::nullopt;

    // Cap by notional.
    const double ub_usd = zfo ? to_human(ub, d0) * book.mid() : to_human(ub, d1);

    // Cheap pre-filter: marginal edge falls from `excess` at size 0 to zero at the bound, so
    // the gross profit available is about excess * notional / 2. If even 1.5x that cannot
    // pay for gas and the minimum profit, skip the search (one quote instead of ~30).
    const double excess = static_cast<double>(zfo ? p_dex / target_price - 1.0L : target_price / p_dex - 1.0L);
    const double optimistic = 0.75 * excess * std::min(ub_usd, p_.max_notional_usd);
    if (optimistic - gas_usd < p_.min_profit_usd) return std::nullopt;
    long double ub_ld = ub.to_long_double();
    if (ub_usd > p_.max_notional_usd) ub_ld *= p_.max_notional_usd / ub_usd;

    // Golden-section search on the fraction of the bound (profit is unimodal in size:
    // DEX price impact and CEX book depth both make marginal profit decreasing).
    auto profit_at = [&](long double frac) {
        return evaluate(pool, book, zfo, U256::from_long_double(ub_ld * frac), gas_usd).net_usd;
    };
    constexpr long double kPhi = 0.6180339887498948482L;
    long double a = 0.0L, b = 1.0L;
    long double c = b - kPhi * (b - a), d = a + kPhi * (b - a);
    double fc = profit_at(c), fd = profit_at(d);
    for (int i = 0; i < p_.search_iters; ++i) {
        if (fc > fd) {
            b = d;
            d = c;
            fd = fc;
            c = b - kPhi * (b - a);
            fc = profit_at(c);
        } else {
            a = c;
            c = d;
            fc = fd;
            d = a + kPhi * (b - a);
            fd = profit_at(d);
        }
    }
    const long double best = fc > fd ? c : d;
    ArbQuote q = evaluate(pool, book, zfo, U256::from_long_double(ub_ld * best), gas_usd);
    // The bound itself is a candidate when the CEX book is deep enough.
    const ArbQuote edge = evaluate(pool, book, zfo, U256::from_long_double(ub_ld), gas_usd);
    if (edge.net_usd > q.net_usd) q = edge;
    if (q.net_usd < p_.min_profit_usd) return std::nullopt;
    return q;
}

}  // namespace tidepool::strategy
