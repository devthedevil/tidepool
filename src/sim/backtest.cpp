// SPDX-License-Identifier: MIT
#include "tidepool/sim/backtest.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>

#include "tidepool/core/units.hpp"

namespace tidepool::sim {

using namespace amm;
using strategy::ArbQuote;
using strategy::Arbitrageur;
using strategy::LiquidityManager;

const char* to_string(ExecMode m) {
    return m == ExecMode::NaivePublic ? "naive-public" : "mev-aware";
}

namespace {

constexpr std::uint64_t kOwnerFullRange = 1;
constexpr std::uint64_t kOwnerConcentrated = 2;

enum class Outcome { Filled, Reverted, LostRace, NotIncluded };

struct ExecResult {
    Outcome outcome = Outcome::NotIncluded;
    SwapResult result{};
    exec::Route route = exec::Route::PublicMempool;
    bool sandwiched = false;
    bool front_run = false;  // copied by a generalised front-runner
    double mev_loss_usd = 0, gas_usd = 0, tip_usd = 0;
};

struct World {
    const BacktestConfig& cfg;
    Pool& pool;
    CexMarket& mkt;
    exec::GasModel& gas;
    Rng& rng;
    exec::ExecutionRouter router;
    double mid = 0;
    int d0 = 18, d1 = 6;

    double usd_per_raw(bool token0) const {
        return token0 ? mid / std::pow(10.0, d0) : 1.0 / std::pow(10.0, d1);
    }

    /// Routes one of our swaps and executes it against the live pool.
    ///  decision_state: pool as seen when the order was decided (before same-block competitors)
    ///  value_usd:      expected profit (arb) or value at stake (rebalance), for routing
    ///  lost_race:      a competitor's transaction landed first in this block
    ///  race_move_bps:  how far a competitor's arb would move our output price
    ///  copy_frontrun:  for public arbitrage, lets a front-runner replicate the trade first
    ExecResult execute(const Pool& decision_state, const SwapParams& params, const U256& quoted_out,
                       double value_usd, double p_race, bool lost_race, double race_move_bps = 0.0,
                       const std::function<void()>& copy_frontrun = {}) {
        ExecResult x;
        const double in_usd = usd_per_raw(params.zero_for_one);
        const double out_usd = usd_per_raw(!params.zero_for_one);
        const double gas_usd = gas.cost_quote(gas.usage().swap, mid);
        const double revert_gas_usd = gas.cost_quote(gas.usage().revert, mid);

        U256 min_out;
        if (cfg.exec_mode == ExecMode::MevAware) {
            const exec::RouteDecision d =
                router.decide(decision_state, params, quoted_out, in_usd, out_usd, value_usd, gas_usd,
                              revert_gas_usd, p_race, race_move_bps, static_cast<bool>(copy_frontrun));
            x.route = d.route;
            min_out = d.min_out;
            if (d.route == exec::Route::PrivateBundle) x.tip_usd = d.tip_usd;
        } else {
            x.route = exec::Route::PublicMempool;
            min_out = U256::from_long_double(quoted_out.to_long_double() *
                                             (1.0L - cfg.naive_slippage_bps * 1e-4L));
        }

        if (x.route == exec::Route::PrivateBundle) {
            // Bundles execute against the simulated state or not at all (revert protection).
            if (lost_race) {
                x.outcome = Outcome::LostRace;
                x.tip_usd = 0;
                return x;
            }
            if (rng.bernoulli(router.params().private_miss_prob)) {
                x.outcome = Outcome::NotIncluded;
                x.tip_usd = 0;
                return x;
            }
            const SwapResult q = pool.quote(params);
            if (q.amount_out < min_out) {  // state moved: builder drops the bundle
                x.outcome = Outcome::NotIncluded;
                x.tip_usd = 0;
                return x;
            }
            x.result = pool.swap(params);
            x.outcome = Outcome::Filled;
            x.gas_usd = gas_usd;
            return x;
        }

        // Public mempool: the transaction meets whatever state it lands on.
        if (copy_frontrun && value_usd > router.params().searcher_min_profit_usd &&
            rng.bernoulli(router.params().p_frontrun_copy)) {
            copy_frontrun();
            x.front_run = true;
        }
        SwapResult q;
        try {
            q = pool.quote(params);
        } catch (const Revert&) {
            x.outcome = Outcome::Reverted;
            x.gas_usd = revert_gas_usd;
            return x;
        }
        if (q.amount_out < min_out) {
            x.outcome = Outcome::Reverted;
            x.gas_usd = revert_gas_usd;
            return x;
        }
        const exec::SandwichResult sw = exec::max_sandwich(pool, params, min_out, in_usd, out_usd, gas_usd,
                                                           router.params().searcher_min_profit_usd);
        if (sw.profitable && rng.bernoulli(router.params().p_sandwich_if_profitable)) {
            const auto front = pool.swap(SwapParams{params.zero_for_one, {sw.front_run_in, true}, std::nullopt});
            x.result = pool.swap(params);
            pool.swap(SwapParams{!params.zero_for_one, {front.amount_out, true}, std::nullopt});
            x.sandwiched = true;
            x.mev_loss_usd = (q.amount_out.to_double() - x.result.amount_out.to_double()) * out_usd;
        } else {
            x.result = pool.swap(params);
        }
        x.outcome = Outcome::Filled;
        x.gas_usd = gas_usd;
        return x;
    }
};

double annualised_sharpe(const std::vector<double>& hourly_pnl) {
    if (hourly_pnl.size() < 3) return 0.0;
    double mean = 0;
    for (double v : hourly_pnl) mean += v;
    mean /= static_cast<double>(hourly_pnl.size());
    double var = 0;
    for (double v : hourly_pnl) var += (v - mean) * (v - mean);
    var /= static_cast<double>(hourly_pnl.size() - 1);
    if (var <= 0) return 0.0;
    return mean / std::sqrt(var) * std::sqrt(24.0 * 365.0);
}

}  // namespace

BacktestReport run_backtest(const BacktestConfig& cfg) {
    const auto wall0 = std::chrono::steady_clock::now();
    BacktestReport rep;
    rep.name = cfg.name;
    rep.seed = cfg.seed;
    rep.days = cfg.days;

    Rng rng(cfg.seed * 0x9E3779B97F4A7C15ULL + 17);
    CexMarket mkt(cfg.market, cfg.seed);
    exec::GasModel gas(cfg.gas);
    risk::RiskEngine risk(cfg.limits);

    // ---- pool and passive background liquidity ----
    const int d0 = 18, d1 = 6;
    Pool pool({cfg.fee_pips, cfg.tick_spacing, d0, d1},
              sqrt_price_x96_from_price(cfg.market.initial_price, d0, d1));
    std::unique_ptr<VolatilityFeeHook> hook;
    if (cfg.dynamic_fee_hook) {
        hook = std::make_unique<VolatilityFeeHook>(cfg.hook);
        pool.set_hooks(hook.get());
    }
    const double p0 = cfg.market.initial_price;
    rep.start_price = p0;
    auto mint_background = [&](std::uint64_t owner, int lo, int hi, double usd) {
        const U256 a0 = to_raw(usd / 2 / p0, d0), a1 = to_raw(usd / 2, d1);
        const u128 L = get_liquidity_for_amounts(pool.sqrt_price(), get_sqrt_ratio_at_tick(lo),
                                                 get_sqrt_ratio_at_tick(hi), a0, a1);
        if (L > 0) pool.mint(owner, lo, hi, L);
    };
    const int sp = cfg.tick_spacing;
    mint_background(kOwnerFullRange, floor_to_spacing(kMinTick, sp) + sp, floor_to_spacing(kMaxTick, sp),
                    cfg.background_full_range_usd);
    const int band = static_cast<int>(std::log(1.0 + cfg.background_range_pct) / std::log(1.0001));
    mint_background(kOwnerConcentrated, floor_to_spacing(pool.tick() - band, sp),
                    floor_to_spacing(pool.tick() + band, sp), cfg.background_concentrated_usd);

    // ---- agents ----
    World w{cfg, pool, mkt, gas, rng, exec::ExecutionRouter(cfg.router), p0, d0, d1};
    Arbitrageur competitor({cfg.arb.cex_taker_fee_bps, cfg.competitor.min_profit_usd, 5e6, 28});
    Arbitrageur desk(cfg.arb);

    const double sigma_block =
        cfg.market.annual_vol * std::sqrt(cfg.block_seconds / (365.0 * 86400.0));
    LiquidityManager lm(pool, cfg.range, cfg.block_seconds, sigma_block);
    risk::PerpHedger hedger(cfg.hedge);
    if (cfg.lp_enabled)
        lm.deposit(to_raw(cfg.lp_capital_usd / 2 / p0, d0), to_raw(cfg.lp_capital_usd / 2, d1));
    LpStats& lp = rep.lp;
    ArbStats& ab = rep.arb;
    lp.capital_usd = cfg.lp_enabled ? cfg.lp_capital_usd : 0.0;

    // LVR / fee accrual baselines
    double prev_mid = p0, prev_v = 0, prev_x = 0, fees_seen0 = 0, fees_seen1 = 0;
    double lp_cash = 0;  // gas and tips paid (negative)
    double peak = 0, abs_delta_sum = 0, day_peak = 0;
    std::uint64_t in_range_blocks = 0;
    std::vector<double> hourly;
    double last_hour_pnl = 0;

    const auto blocks = static_cast<std::uint64_t>(cfg.days * 86400.0 / cfg.block_seconds);
    const auto blocks_per_day = static_cast<std::uint64_t>(86400.0 / cfg.block_seconds);
    const auto blocks_per_hour = static_cast<std::uint64_t>(3600.0 / cfg.block_seconds);
    rep.blocks = blocks;

    for (std::uint64_t b = 1; b <= blocks; ++b) {
        mkt.step(cfg.block_seconds);
        gas.on_block(rng);
        risk.on_block(b);
        const double mid = mkt.mid();
        w.mid = mid;
        const CexBook book = mkt.book();
        const double swap_gas_usd = gas.cost_quote(gas.usage().swap, mid);

        // ---------------- 1. arbitrage race ----------------
        const std::optional<ArbQuote> theirs =
            cfg.competitor.enabled ? competitor.find(pool, book, swap_gas_usd) : std::nullopt;
        const std::optional<ArbQuote> ours =
            (cfg.arb_enabled && !risk.killed()) ? desk.find(pool, book, swap_gas_usd) : std::nullopt;
        const bool they_go_first = theirs && (!ours || rng.bernoulli(cfg.competitor.win_prob));

        std::optional<Pool> decision_state;
        if (ours) decision_state.emplace(pool);  // snapshot for routing / pre-trade simulation

        auto run_competitor = [&] {
            try {
                pool.swap(SwapParams{theirs->zero_for_one, {theirs->amount_in, true}, std::nullopt});
                rep.competitor_arb_volume_usd += theirs->dex_quote_usd;
                rep.pool_volume_usd += theirs->dex_quote_usd;
            } catch (const Revert&) {
            }
        };
        if (they_go_first) run_competitor();

        if (ours) {
            ++ab.opportunities;
            const double eff_px = ours->dex_quote_usd / std::max(ours->base_qty, 1e-18);
            const risk::Decision rd = risk.check({risk::Venue::Dex, ours->dex_quote_usd, eff_px, mid,
                                                  0.0, gas.gas_price_gwei(), false});
            if (!rd.accepted) {
                ++ab.risk_rejected;
            } else {
                ++ab.attempts;
                const SwapParams params{ours->zero_for_one, {ours->amount_in, true}, std::nullopt};
                const double race_move_bps = ours->gross_usd / std::max(ours->dex_quote_usd, 1e-9) * 1e4;
                auto copier = [&] {  // a searcher replays the same arbitrage ahead of us
                    if (auto c = competitor.find(pool, book, swap_gas_usd)) {
                        try {
                            pool.swap(SwapParams{c->zero_for_one, {c->amount_in, true}, std::nullopt});
                            rep.pool_volume_usd += c->dex_quote_usd;
                        } catch (const Revert&) {
                        }
                    }
                };
                const ExecResult x = w.execute(*decision_state, params, ours->amount_out, ours->net_usd,
                                               theirs ? cfg.competitor.win_prob : 0.0, they_go_first,
                                               race_move_bps, copier);
                if (x.front_run) ++ab.front_run;
                if (x.route == exec::Route::PrivateBundle) ++ab.routed_private;
                switch (x.outcome) {
                    case Outcome::LostRace: ++ab.lost_race; break;
                    case Outcome::NotIncluded: ++ab.not_included; break;
                    case Outcome::Reverted:
                        ++ab.reverted;
                        ab.revert_gas_usd += x.gas_usd;
                        ab.realized_pnl_usd -= x.gas_usd;
                        break;
                    case Outcome::Filled: {
                        ++ab.filled;
                        if (x.sandwiched) ++ab.sandwiched;
                        ab.mev_loss_usd += x.mev_loss_usd;
                        // DEX leg as executed
                        double dex_usd, qty;
                        if (params.zero_for_one) {
                            qty = to_human(x.result.amount_in, d0);
                            dex_usd = to_human(x.result.amount_out, d1);
                        } else {
                            dex_usd = to_human(x.result.amount_in, d1);
                            qty = to_human(x.result.amount_out, d0);
                        }
                        // CEX hedge leg, executed after the hedge latency
                        const double moved = mkt.peek_ahead(cfg.arb_hedge_latency_ms / 1000.0) / mid;
                        const double cex_usd =
                            (params.zero_for_one ? book.buy(qty).first : book.sell(qty).first) * moved;
                        const double cex_fee = cex_usd * cfg.arb.cex_taker_fee_bps * kBps;
                        const double pnl = (params.zero_for_one ? dex_usd - cex_usd : cex_usd - dex_usd) -
                                           cex_fee - x.gas_usd - x.tip_usd;
                        const double cex_at_decision =
                            ours->cex_quote_usd * (qty / std::max(ours->base_qty, 1e-18));
                        ab.hedge_slippage_usd += params.zero_for_one ? cex_usd - cex_at_decision
                                                                     : cex_at_decision - cex_usd;
                        ab.expected_pnl_usd += ours->net_usd;
                        ab.realized_pnl_usd += pnl;
                        if (pnl < 0) ++ab.losing_fills;
                        ab.gas_usd += x.gas_usd;
                        ab.tips_usd += x.tip_usd;
                        ab.cex_fees_usd += cex_fee;
                        ab.volume_usd += dex_usd;
                        rep.pool_volume_usd += dex_usd;
                        break;
                    }
                }
            }
        }
        if (theirs && !they_go_first) {
            // Competitor lands after us: re-evaluate against the new state.
            if (auto again = competitor.find(pool, book, swap_gas_usd)) {
                try {
                    pool.swap(SwapParams{again->zero_for_one, {again->amount_in, true}, std::nullopt});
                    rep.competitor_arb_volume_usd += again->dex_quote_usd;
                    rep.pool_volume_usd += again->dex_quote_usd;
                } catch (const Revert&) {
                }
            }
        }

        // ---------------- 2. uninformed flow ----------------
        const int n_noise = rng.poisson(cfg.noise.trades_per_block);
        for (int i = 0; i < n_noise; ++i) {
            const double usd = rng.lognormal(std::log(cfg.noise.median_usd), cfg.noise.log_sigma);
            const bool sell0 = rng.bernoulli(0.5);
            const U256 amt = sell0 ? to_raw(usd / mid, d0) : to_raw(usd, d1);
            if (amt.is_zero()) continue;
            try {
                pool.swap(SwapParams{sell0, {amt, true}, std::nullopt});
                rep.noise_volume_usd += usd;
                rep.pool_volume_usd += usd;
            } catch (const Revert&) {
            }
        }

        // ---------------- 3. our LP book ----------------
        if (cfg.lp_enabled) {
            lm.on_price(mid);
            // Accrue fees and LVR since the last block, before acting.
            const Amounts pr = lm.principal();
            const double x0 = to_human(pr.amount0, d0);
            const double v = x0 * mid + to_human(pr.amount1, d1);
            if (lm.has_position()) lp.lvr_usd += prev_x * (mid - prev_mid) - (v - prev_v);
            const Amounts unc = lm.uncollected_fees();
            const double u0 = to_human(unc.amount0, d0), u1 = to_human(unc.amount1, d1);
            lp.fees_usd += (u0 - fees_seen0) * mid + (u1 - fees_seen1);
            fees_seen0 = u0;
            fees_seen1 = u1;
            prev_mid = mid;
            prev_v = v;
            prev_x = x0;

            const double unhedged_now = x0 + u0 + to_human(lm.idle0(), d0) + hedger.position();
            std::optional<strategy::RangeTarget> tgt;
            if (!risk.killed()) tgt = lm.wants_rebalance(b, unhedged_now);
            if (tgt) {
                try {
                    if (lm.has_position()) {
                        lm.close();
                        lp_cash -= gas.cost_quote(gas.usage().burn_and_collect, mid);
                        lp.gas_usd += gas.cost_quote(gas.usage().burn_and_collect, mid);
                    }
                    fees_seen0 = fees_seen1 = 0;
                    if (auto sw = lm.ratio_swap(*tgt)) {
                        // Child order: clip to the per-order risk limit; the remainder is
                        // worked on the next blocks (no position is opened until it is).
                        SwapResult q = pool.quote(*sw);
                        double in_usd = sw->zero_for_one ? to_human(q.amount_in, d0) * mid : to_human(q.amount_in, d1);
                        const double clip = 0.95 * cfg.limits.max_order_notional;
                        bool clipped = false;
                        if (in_usd > clip) {
                            sw->amount.magnitude =
                                U256::from_long_double(sw->amount.magnitude.to_long_double() * (clip / in_usd));
                            q = pool.quote(*sw);
                            in_usd = clip;
                            clipped = true;
                        }
                        const risk::Decision rd = risk.check({risk::Venue::Dex, in_usd, 0.0, mid, 0.0,
                                                              gas.gas_price_gwei(), true});
                        if (rd.accepted) {
                            const Pool snapshot = pool;
                            const ExecResult x = w.execute(snapshot, *sw, q.amount_out, in_usd * 0.003, 0.0, false);
                            if (x.outcome == Outcome::Filled) {
                                lm.apply_swap(*sw, x.result);
                                const double vin = sw->zero_for_one ? to_human(x.result.amount_in, d0) * mid
                                                                    : to_human(x.result.amount_in, d1);
                                const double vout = sw->zero_for_one ? to_human(x.result.amount_out, d1)
                                                                     : to_human(x.result.amount_out, d0) * mid;
                                lp.rebalance_swap_cost_usd += vin - vout;
                                if (x.sandwiched) ++lp.swaps_sandwiched;
                                lp.mev_loss_usd += x.mev_loss_usd;
                            }
                            lp_cash -= x.gas_usd + x.tip_usd;
                            lp.gas_usd += x.gas_usd;
                            lp.tips_usd += x.tip_usd;
                        }
                        if (clipped) ++lp.child_swaps;
                    }
                    if (lm.open(*tgt, b)) {
                        lp_cash -= gas.cost_quote(gas.usage().mint_new_position, mid);
                        lp.gas_usd += gas.cost_quote(gas.usage().mint_new_position, mid);
                    }
                } catch (const Revert&) {
                    ++lp.failed_actions;  // never expected; counted so a test can assert on it
                }
                const Amounts np = lm.principal();
                prev_x = to_human(np.amount0, d0);
                prev_v = prev_x * mid + to_human(np.amount1, d1);
            }
            if (lm.in_range()) ++in_range_blocks;

            // ---------------- 4. hedge ----------------
            hedger.accrue_funding(cfg.block_seconds, mid, cfg.market.funding_rate_annual);
            const Amounts pr2 = lm.principal();
            const Amounts unc2 = lm.uncollected_fees();
            const double exposure = to_human(pr2.amount0, d0) + to_human(unc2.amount0, d0) + to_human(lm.idle0(), d0);
            hedger.rebalance(exposure, mkt, risk);
            const double unhedged = exposure + hedger.position();
            abs_delta_sum += std::fabs(unhedged);
            lp.max_abs_unhedged_delta = std::max(lp.max_abs_unhedged_delta, std::fabs(unhedged));

            // ---------------- 5. mark to market ----------------
            const double value = (to_human(pr2.amount0, d0) + to_human(unc2.amount0, d0) + to_human(lm.idle0(), d0)) * mid +
                                 to_human(pr2.amount1, d1) + to_human(unc2.amount1, d1) + to_human(lm.idle1(), d1) +
                                 hedger.mtm(mid) + lp_cash;
            lp.net_pnl_usd = value - cfg.lp_capital_usd;
        }

        const double total_pnl = lp.net_pnl_usd + ab.realized_pnl_usd;
        const bool new_day = b % blocks_per_day == 0;
        risk.on_pnl(total_pnl, new_day);
        peak = std::max(peak, total_pnl);
        lp.max_drawdown_usd = std::max(lp.max_drawdown_usd, peak - total_pnl);
        if (new_day) day_peak = total_pnl;
        day_peak = std::max(day_peak, total_pnl);
        lp.worst_day_usd = std::max(lp.worst_day_usd, day_peak - total_pnl);
        if (b % blocks_per_hour == 0) {
            hourly.push_back(total_pnl - last_hour_pnl);
            last_hour_pnl = total_pnl;
        }
        if (cfg.series_every_blocks > 0 && b % static_cast<std::uint64_t>(cfg.series_every_blocks) == 0) {
            SeriesPoint s;
            s.hours = static_cast<double>(b) * cfg.block_seconds / 3600.0;
            s.cex_mid = mid;
            s.pool_price = static_cast<double>(pool.price());
            s.lp_net_pnl = lp.net_pnl_usd;
            s.arb_pnl = ab.realized_pnl_usd;
            s.lower = lm.current().lower;
            s.upper = lm.current().upper;
            s.in_range = lm.in_range();
            const Amounts pr3 = lm.principal();
            s.unhedged_delta = to_human(pr3.amount0, d0) + to_human(lm.idle0(), d0) + hedger.position();
            rep.series.push_back(s);
        }
    }

    rep.end_price = mkt.mid();
    if (cfg.lp_enabled) {
        lp.rebalances = lm.rebalances();
        lp.hedge_trades = hedger.trades();
        lp.hedge_cost_usd = hedger.fees_paid() + hedger.slippage_paid();
        lp.funding_usd = hedger.funding_paid();
        lp.directional_usd = lp.net_pnl_usd - (lp.fees_usd - lp.lvr_usd - lp.rebalance_swap_cost_usd -
                                                lp.gas_usd - lp.tips_usd - lp.hedge_cost_usd - lp.funding_usd);
        lp.time_in_range = static_cast<double>(in_range_blocks) / static_cast<double>(blocks);
        lp.avg_abs_unhedged_delta = abs_delta_sum / static_cast<double>(blocks);
        lp.fee_apr = lp.fees_usd / cfg.lp_capital_usd * 365.0 / cfg.days;
        lp.net_apr = lp.net_pnl_usd / cfg.lp_capital_usd * 365.0 / cfg.days;
    }
    lp.sharpe = annualised_sharpe(hourly);
    rep.risk.accepted = risk.accepted();
    for (int i = 0; i < static_cast<int>(risk::Reject::Count_); ++i)
        rep.risk.rejected[i] = risk.rejected(static_cast<risk::Reject>(i));
    rep.risk.killed = risk.killed();
    rep.risk.kill_reason = std::string(risk.kill_reason());
    rep.wall_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count();
    return rep;
}

}  // namespace tidepool::sim
