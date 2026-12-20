// SPDX-License-Identifier: MIT
#include "tidepool/exec/mev.hpp"

#include <cmath>
#include <limits>

namespace tidepool::exec {

using amm::Pool;
using amm::SwapParams;

const char* to_string(Route r) {
    return r == Route::PublicMempool ? "public" : "private";
}

double prob_adverse_move(double tol_bps, double sigma_bps) {
    if (sigma_bps <= 0) return 0.0;
    return 0.5 * std::erfc(tol_bps / (sigma_bps * std::sqrt(2.0)));
}

namespace {

// Victim output after an attacker front-run of `a` (0 if the victim would revert).
U256 victim_out_after(const Pool& pool, const SwapParams& victim, const U256& a) {
    try {
        if (a.is_zero()) return pool.quote(victim).amount_out;
        Pool p = pool;
        p.swap(SwapParams{victim.zero_for_one, {a, true}, std::nullopt});
        return p.quote(victim).amount_out;
    } catch (const Revert&) {
        return U256{};
    }
}

}  // namespace

SandwichResult max_sandwich(const Pool& pool, const SwapParams& victim, const U256& victim_min_out,
                            double in_token_usd, double out_token_usd, double attacker_gas_usd,
                            double attacker_min_profit_usd) {
    SandwichResult res;
    U256 clean_out;
    try {
        clean_out = pool.quote(victim).amount_out;
    } catch (const Revert&) {
        return res;
    }
    if (clean_out < victim_min_out || clean_out == victim_min_out) return res;  // no room

    // Largest front-run that still lets the victim clear its minimum (output is monotone
    // decreasing in the front-run size): exponential bracket, then bisection.
    U256 lo{0}, hi = victim.amount.magnitude;
    for (int i = 0; i < 40 && victim_out_after(pool, victim, hi) >= victim_min_out; ++i) hi = hi + hi;
    for (int i = 0; i < 28; ++i) {  // ~4e-9 relative precision is plenty
        const U256 mid = (lo + hi) >> 1;
        if (mid == lo) break;
        if (victim_out_after(pool, victim, mid) >= victim_min_out) lo = mid;
        else hi = mid;
    }
    if (lo.is_zero()) return res;

    // Attacker P&L (input-token raw units) for a front-run of size f. Larger fronts extract
    // more from the victim but pay the LP fee on more volume, so the optimum can sit inside
    // the feasible region rather than at its edge.
    auto attack = [&](const U256& f, U256* victim_out) -> double {
        try {
            Pool p = pool;
            const auto front = p.swap(SwapParams{victim.zero_for_one, {f, true}, std::nullopt});
            const auto v = p.swap(victim);
            if (v.amount_out < victim_min_out) return -1e300;
            const auto back = p.swap(SwapParams{!victim.zero_for_one, {front.amount_out, true}, std::nullopt});
            if (victim_out) *victim_out = v.amount_out;
            return back.amount_out.to_double() - f.to_double();
        } catch (const Revert&) {
            return -1e300;
        }
    };
    constexpr long double kPhi = 0.6180339887498948482L;
    const long double span = lo.to_long_double();
    long double a = 0.0L, b = 1.0L, c = b - kPhi, d = kPhi;
    double fc = attack(U256::from_long_double(span * c), nullptr);
    double fd = attack(U256::from_long_double(span * d), nullptr);
    for (int i = 0; i < 24; ++i) {
        if (fc > fd) {
            b = d; d = c; fd = fc;
            c = b - kPhi * (b - a);
            fc = attack(U256::from_long_double(span * c), nullptr);
        } else {
            a = c; c = d; fc = fd;
            d = a + kPhi * (b - a);
            fd = attack(U256::from_long_double(span * d), nullptr);
        }
    }
    long double best = fc > fd ? c : d;
    if (attack(lo, nullptr) > std::max(fc, fd)) best = 1.0L;
    const U256 front = best >= 1.0L ? lo : U256::from_long_double(span * best);
    U256 v_out;
    const double profit_raw = attack(front, &v_out);
    if (profit_raw < -1e299) return res;
    res.front_run_in = front;
    res.victim_out_attacked = v_out;
    res.attacker_profit_usd = profit_raw * in_token_usd;
    res.victim_loss_usd = (clean_out.to_double() - v_out.to_double()) * out_token_usd;
    res.profitable = res.attacker_profit_usd - 2.0 * attacker_gas_usd > attacker_min_profit_usd;
    return res;
}

RouteDecision ExecutionRouter::decide(const Pool& pool, const SwapParams& swap,
                                      const U256& quoted_out, double in_token_usd,
                                      double out_token_usd, double value_usd, double gas_usd,
                                      double revert_gas_usd, double p_race, double race_move_bps,
                                      bool copyable) const {
    RouteDecision best;
    best.expected_cost_public = std::numeric_limits<double>::infinity();
    const double value = std::max(value_usd, 0.0);
    // In public, a profitable arb can also be copied by a generalised front-runner.
    const double p_copy = (copyable && value > p_.searcher_min_profit_usd) ? p_.p_frontrun_copy : 0.0;
    const double p_beaten = 1.0 - (1.0 - p_race) * (1.0 - p_copy);

    for (double tol : p_.tolerances_bps) {
        const U256 min_out =
            U256::from_long_double(quoted_out.to_long_double() * (1.0L - tol * 1e-4L));
        const SandwichResult sw = max_sandwich(pool, swap, min_out, in_token_usd, out_token_usd,
                                               gas_usd, p_.searcher_min_profit_usd);
        // Beaten to the trade: with a tolerance tighter than the competitor's price move we
        // revert (gas burned, edge forgone); with a looser one we fill at a loss (~ the edge).
        const double beaten_cost = tol < race_move_bps ? revert_gas_usd + value : gas_usd + 2.0 * value;
        const double p_drift = prob_adverse_move(tol, p_.block_vol_bps);
        const double sandwich_cost = sw.profitable ? p_.p_sandwich_if_profitable * sw.victim_loss_usd : 0.0;
        const double clean_cost = p_drift * (revert_gas_usd + value) + (1.0 - p_drift) * (gas_usd + sandwich_cost);
        const double cost = p_beaten * beaten_cost + (1.0 - p_beaten) * clean_cost;
        if (cost < best.expected_cost_public) {
            best.expected_cost_public = cost;
            best.slippage_bps = tol;
            best.min_out = min_out;
            best.sandwich = sw;
        }
    }

    // Private: no sandwich and no paid reverts, but a tip and some chance of missing the block.
    const double tip = std::max(p_.private_min_tip_usd, p_.private_tip_fraction * value);
    const double p_miss = 1.0 - (1.0 - p_.private_miss_prob) * (1.0 - p_race);
    best.tip_usd = tip;
    best.expected_cost_private = p_miss * value + (1.0 - p_miss) * (gas_usd + tip);
    best.route = best.expected_cost_private <= best.expected_cost_public ? Route::PrivateBundle
                                                                         : Route::PublicMempool;
    if (best.route == Route::PrivateBundle) {
        // Inside a bundle the transaction executes against the simulated state, so a tight
        // minimum is safe: any deviation means the bundle is dropped, not a paid revert.
        best.slippage_bps = p_.tolerances_bps.front();
        best.min_out = U256::from_long_double(quoted_out.to_long_double() *
                                              (1.0L - best.slippage_bps * 1e-4L));
    }
    return best;
}

}  // namespace tidepool::exec
