// SPDX-License-Identifier: MIT
#include <cmath>
#include <thread>

#include "test_framework.hpp"
#include "tidepool/amm/hooks.hpp"
#include "tidepool/core/units.hpp"
#include "tidepool/exec/mev.hpp"
#include "tidepool/risk/hedger.hpp"
#include "tidepool/sim/backtest.hpp"
#include "tidepool/strategy/arbitrage.hpp"
#include "tidepool/strategy/liquidity_manager.hpp"
#include "tidepool/util/latency.hpp"
#include "tidepool/util/spsc_queue.hpp"

using namespace tidepool;
using namespace tidepool::amm;

namespace {

Pool eth_usdc(double price = 3000.0, double tvl = 100e6) {
    Pool pool({500, 10, 18, 6}, sqrt_price_x96_from_price(price, 18, 6));
    auto mint = [&](std::uint64_t owner, int lo, int hi, double usd) {
        const u128 L = get_liquidity_for_amounts(pool.sqrt_price(), get_sqrt_ratio_at_tick(lo),
                                                 get_sqrt_ratio_at_tick(hi), to_raw(usd / 2 / price, 18),
                                                 to_raw(usd / 2, 6));
        pool.mint(owner, lo, hi, L);
    };
    mint(1, -887270, 887270, 0.4 * tvl);
    mint(2, floor_to_spacing(pool.tick() - 953, 10), floor_to_spacing(pool.tick() + 953, 10), 0.6 * tvl);
    return pool;
}

sim::CexBook book_at(double mid) {
    sim::MarketParams mp;
    mp.initial_price = mid;
    return sim::CexMarket(mp, 1).book();
}

}  // namespace

// ------------------------------------------------------------------ arbitrage

TEST(arb_none_inside_no_arbitrage_band) {
    const Pool pool = eth_usdc();
    const strategy::Arbitrageur arb;
    CHECK(!arb.find(pool, book_at(3000.0), 5.0).has_value());
    CHECK(!arb.find(pool, book_at(3000.0 * 1.0004), 5.0).has_value());  // 4 bp < fees
}

TEST(arb_direction_and_optimal_size) {
    const Pool pool = eth_usdc();
    const strategy::Arbitrageur arb;
    const auto book = book_at(3000.0 * 1.002);  // CEX 20 bp above the pool
    const auto q = arb.find(pool, book, 5.0);
    CHECK(q.has_value());
    CHECK(!q->zero_for_one);  // buy ETH on the DEX, sell on the CEX
    CHECK(q->net_usd > 0);
    // Golden-section result is (close to) a local maximum.
    const long double base = q->amount_in.to_long_double();
    for (long double f : {0.8L, 0.95L, 1.05L, 1.2L}) {
        const auto alt = arb.evaluate(pool, book, false, U256::from_long_double(base * f), 5.0);
        CHECK(alt.net_usd <= q->net_usd + 0.05);
    }
    // Mirror case: CEX below the pool -> sell ETH on the DEX.
    const auto q2 = arb.find(pool, book_at(3000.0 * 0.998), 5.0);
    CHECK(q2.has_value());
    CHECK(q2->zero_for_one);
}

TEST(arb_execution_closes_the_gap) {
    Pool pool = eth_usdc();
    const strategy::Arbitrageur arb;
    const auto book = book_at(3000.0 * 1.003);
    const double before = std::fabs(strategy::Arbitrageur::mispricing_bps(pool, book.mid()));
    const auto q = arb.find(pool, book, 5.0);
    CHECK(q.has_value());
    pool.swap(SwapParams{q->zero_for_one, {q->amount_in, true}, std::nullopt});
    const double after = std::fabs(strategy::Arbitrageur::mispricing_bps(pool, book.mid()));
    // The optimal trade stops where the marginal DEX price meets the marginal CEX price
    // (deeper book levels are worse), so the gap narrows but need not close.
    CHECK(after < 0.6 * before);
    CHECK(after > 5.0);  // and never overshoots through the fee band
}

// ------------------------------------------------------------------ MEV

TEST(sandwich_bounded_by_victim_tolerance) {
    const Pool pool = eth_usdc(3000.0, 20e6);  // shallower pool: sandwiches pay
    const SwapParams victim{false, {to_raw(1'000'000, 6), true}, std::nullopt};
    const U256 clean = pool.quote(victim).amount_out;
    double prev_loss = 0.0;
    for (double tol : {10.0, 50.0, 100.0}) {
        const U256 min_out = U256::from_long_double(clean.to_long_double() * (1.0L - tol * 1e-4L));
        const auto s = exec::max_sandwich(pool, victim, min_out, 1e-6, 3000 / 1e18, 5.0);
        CHECK(s.victim_out_attacked >= min_out);  // the victim never reverts in the attack
        CHECK(s.victim_loss_usd >= prev_loss - 1e-6);
        CHECK(s.victim_loss_usd <= 1e6 * tol * 1e-4 * 1.01);  // at most the tolerance
        prev_loss = s.victim_loss_usd;
    }
    CHECK(prev_loss > 0);
    // A zero-tolerance order cannot be sandwiched.
    const auto none = exec::max_sandwich(pool, victim, clean, 1e-6, 3000 / 1e18, 5.0);
    CHECK(!none.profitable);
    CHECK(none.front_run_in.is_zero());
}

TEST(router_prefers_private_for_contested_arbs) {
    const Pool pool = eth_usdc();
    const exec::ExecutionRouter router;
    const SwapParams sp{false, {to_raw(200'000, 6), true}, std::nullopt};
    const U256 out = pool.quote(sp).amount_out;
    const auto d = router.decide(pool, sp, out, 1e-6, 3000 / 1e18, 150.0, 5.0, 1.7, 0.5, 6.0, true);
    CHECK(d.route == exec::Route::PrivateBundle);
    CHECK(d.expected_cost_private < d.expected_cost_public);
    // Tiny, uncontested, unsandwichable order: the private tip is not worth it.
    const SwapParams tiny{false, {to_raw(500, 6), true}, std::nullopt};
    const auto d2 = router.decide(pool, tiny, pool.quote(tiny).amount_out, 1e-6, 3000 / 1e18, 0.2, 5.0, 1.7,
                                  0.0, 0.0, false);
    CHECK(d2.route == exec::Route::PublicMempool);
}

TEST(prob_adverse_move_shape) {
    CHECK_NEAR(exec::prob_adverse_move(0.0, 4.0), 0.5, 1e-12);
    CHECK(exec::prob_adverse_move(8.0, 4.0) < 0.03);
    CHECK(exec::prob_adverse_move(4.0, 4.0) > exec::prob_adverse_move(8.0, 4.0));
}

// ------------------------------------------------------------------ risk

TEST(risk_engine_checks_and_kill_switch) {
    risk::RiskLimits lim;
    lim.max_order_notional = 100'000;
    lim.max_abs_delta = 10;
    lim.max_orders_per_block = 3;
    lim.max_daily_loss = 5'000;
    risk::RiskEngine r(lim);
    r.on_block(1);
    using risk::Reject;
    using risk::Venue;
    CHECK(r.check({Venue::Dex, 50'000, 3001, 3000, 2, 20, false}).accepted);
    CHECK(r.check({Venue::Dex, 150'000, 3001, 3000, 2, 20, false}).reason == Reject::MaxNotional);
    CHECK(r.check({Venue::Dex, 50'000, 3001, 3000, 12, 20, false}).reason == Reject::MaxDelta);
    CHECK(r.check({Venue::Cex, 50'000, 0, 3000, 12, 0, true}).accepted);  // hedges may reduce risk
    CHECK(r.check({Venue::Dex, 50'000, 3100, 3000, 2, 20, false}).reason == Reject::PriceBand);
    CHECK(r.check({Venue::Dex, 50'000, 3001, 3000, 2, 900, false}).reason == Reject::GasPrice);
    CHECK(r.check({Venue::Dex, 1'000, 3001, 3000, 2, 20, false}).accepted);
    CHECK(r.check({Venue::Dex, 1'000, 3001, 3000, 2, 20, false}).reason == Reject::RateLimit);
    r.on_block(2);
    CHECK(r.check({Venue::Dex, 1'000, 3001, 3000, 2, 20, false}).accepted);

    r.on_pnl(1'000, false);
    r.on_pnl(-3'000, false);
    CHECK(!r.killed());
    r.on_pnl(-4'500, false);  // 5.5k below the day's high-water mark
    CHECK(r.killed());
    // Reduce-only: a hedge that shrinks exposure passes, anything else is blocked.
    r.on_block(3);
    CHECK(r.check({Venue::Cex, 30'000, 0, 3000, 2.0, 0, true, 12.0}).accepted);
    CHECK(r.check({Venue::Cex, 30'000, 0, 3000, 14.0, 0, true, 12.0}).reason == Reject::KillSwitch);
    CHECK(r.check({Venue::Dex, 1'000, 3001, 3000, 0.0, 20, false, 12.0}).reason == Reject::KillSwitch);
    r.on_pnl(10'000, true);  // latches: recovery does not re-arm it
    CHECK(r.killed());
    r.reset_kill_switch();
    CHECK(!r.killed());
}

TEST(hedger_keeps_exposure_in_band_and_clips_orders) {
    sim::CexMarket mkt(sim::MarketParams{}, 3);
    risk::RiskLimits lim;
    lim.max_order_notional = 150'000;  // ~50 ETH per child order
    risk::RiskEngine risk(lim);
    risk::PerpHedger h({true, 1.0, 1.5, 2.0, 3.0});
    const double exposure = 180.0;  // long ETH from an LP position
    int blocks = 0;
    for (; blocks < 10 && std::fabs(exposure + h.position()) > 1.5; ++blocks) {
        risk.on_block(static_cast<std::uint64_t>(blocks));
        const double q = h.rebalance(exposure, mkt, risk);
        CHECK(std::fabs(q) * mkt.mid() <= lim.max_order_notional);
    }
    CHECK(blocks >= 4);  // needed several child orders
    CHECK(std::fabs(exposure + h.position()) <= 1.5);
    CHECK(h.fees_paid() > 0);
    // Short perp pays negative funding when the rate is positive (shorts receive).
    const double before = h.funding_paid();
    h.accrue_funding(86400, mkt.mid(), 0.10);
    CHECK(h.funding_paid() < before);
}

// ------------------------------------------------------------------ LP management

TEST(liquidity_manager_range_ratio_and_rebalance) {
    Pool pool = eth_usdc();
    strategy::RangeParams rp;
    rp.mode = strategy::RangeParams::Mode::VolAdaptive;
    strategy::LiquidityManager lm(pool, rp, 12.0, 0.0004, 5'000'000);
    lm.deposit(to_raw(200, 18), to_raw(600'000, 6));  // $1.2M, 50/50

    const auto t = lm.target_range(0.0);
    CHECK(t.lower < pool.tick() && pool.tick() < t.upper);
    CHECK_NEAR((t.lower + t.upper) / 2.0, pool.tick(), 15.0);
    if (auto sw = lm.ratio_swap(t)) lm.apply_swap(*sw, pool.swap(*sw));
    lm.open(t, 1);
    CHECK(lm.in_range());
    // Nearly the whole wallet went into the position.
    CHECK(to_human(lm.idle0(), 18) * 3000 + to_human(lm.idle1(), 6) < 0.01 * 1.2e6);

    // Inventory skew moves the range down when long token0.
    strategy::RangeParams skewed = rp;
    skewed.skew_coeff = 0.5;
    skewed.skew_inventory_ref = 50;
    strategy::LiquidityManager lm2(pool, skewed, 12.0, 0.0004, 6'000'000);
    CHECK(lm2.target_range(+50).upper < lm2.target_range(0).upper);
    CHECK(lm2.target_range(-50).lower > lm2.target_range(0).lower);

    // Higher volatility -> wider range.
    strategy::LiquidityManager calm(pool, rp, 12.0, 0.0002, 7'000'000);
    strategy::LiquidityManager wild(pool, rp, 12.0, 0.0010, 8'000'000);
    CHECK(wild.half_width_ticks() > calm.half_width_ticks());

    // Push the price out of range: a rebalance is requested (after the minimum interval).
    pool.swap(SwapParams{false, {to_raw(60'000'000, 6), true}, std::nullopt});
    CHECK(!lm.in_range());
    CHECK(!lm.wants_rebalance(10, 0).has_value());  // hysteresis
    CHECK(lm.wants_rebalance(1 + static_cast<std::uint64_t>(rp.min_blocks_between), 0).has_value());
    const auto closed = lm.close();
    CHECK(!lm.has_position());
    CHECK(closed.fees.amount1 > U256{0});  // earned fees on the way out of range
}

TEST(position_manager_slippage_check_reverts_cleanly) {
    Pool pool = eth_usdc();
    PositionManager pm(pool, 9'000'000);
    const auto ticks_before = pool.initialized_ticks();
    const int lo = floor_to_spacing(pool.tick() - 1000, 10), hi = floor_to_spacing(pool.tick() + 1000, 10);
    CHECK_THROWS(pm.mint(lo, hi, to_raw(10, 18), to_raw(30'000, 6), to_raw(10, 18), to_raw(30'000, 6)));
    CHECK_EQ(pool.initialized_ticks(), ticks_before);
    const auto m = pm.mint(lo, hi, to_raw(10, 18), to_raw(30'000, 6));
    CHECK(m.liquidity > 0);
    pool.swap(SwapParams{true, {to_raw(50, 18), true}, std::nullopt});
    const auto fees = pm.uncollected_fees(m.token_id);
    CHECK(fees.amount0 > U256{0});
    const auto out = pm.close(m.token_id);
    CHECK(out.amount0 > fees.amount0);
    CHECK(pm.get(m.token_id) == nullptr);
}

TEST(dynamic_fee_hook_raises_fee_with_volatility) {
    Pool pool = eth_usdc();
    VolatilityFeeHook hook({500, 10000, 0.0015, 0.5});
    pool.set_hooks(&hook);
    const auto calm = pool.swap(SwapParams{true, {to_raw(1, 18), true}, std::nullopt});
    CHECK_EQ(calm.fee_pips, 500u);
    for (int i = 0; i < 6; ++i) {  // large alternating moves
        pool.swap(SwapParams{i % 2 == 0, {i % 2 == 0 ? to_raw(3000, 18) : to_raw(9'000'000, 6), true}, std::nullopt});
    }
    const auto hot = pool.swap(SwapParams{true, {to_raw(1, 18), true}, std::nullopt});
    CHECK(hot.fee_pips > 600u);
    CHECK(hot.fee_pips <= 10000u);
}

// ------------------------------------------------------------------ backtest

TEST(backtest_is_deterministic_and_hedge_works) {
    sim::BacktestConfig c;
    c.days = 0.25;
    c.arb_enabled = true;
    const auto a = sim::run_backtest(c);
    const auto b = sim::run_backtest(c);
    CHECK_EQ(a.lp.net_pnl_usd, b.lp.net_pnl_usd);
    CHECK_EQ(a.arb.realized_pnl_usd, b.arb.realized_pnl_usd);
    CHECK_EQ(a.pool_volume_usd, b.pool_volume_usd);
    c.seed = 2;
    const auto d = sim::run_backtest(c);
    CHECK(d.pool_volume_usd != a.pool_volume_usd);

    CHECK(a.lp.avg_abs_unhedged_delta < 3.0);  // hedged within ~2x the band on average
    CHECK(a.arb.filled > 0);
    CHECK(a.arb.losing_fills == 0);  // MEV-aware: private bundles execute as simulated
    // Attribution closes by construction; check the explicit parts are sane.
    CHECK(a.lp.fees_usd > 0);
    CHECK(a.lp.gas_usd > 0);
    CHECK(a.lp.time_in_range > 0.5);
    CHECK_EQ(a.lp.failed_actions, 0);
}

TEST(backtest_large_one_sided_rebalance_is_worked_in_child_orders) {
    // A static, unhedged book whose range is left by a big move ends up one-sided; the
    // ratio swap back is far above the per-order limit and must be sliced over blocks.
    sim::BacktestConfig c;
    c.days = 1.0;
    c.seed = 1003;  // a path that leaves the range
    c.range.mode = strategy::RangeParams::Mode::Static;
    c.range.static_half_width_ticks = 60;
    c.range.recenter_trigger = 1.0;
    c.hedge.enabled = false;
    c.limits.max_abs_delta = 1e9;
    c.limits.max_daily_loss = 1e12;
    c.limits.max_drawdown = 1e12;
    c.limits.max_order_notional = 100'000;
    const auto r = sim::run_backtest(c);
    CHECK(r.lp.rebalances > 1);
    CHECK(r.lp.child_swaps > 0);
    CHECK_EQ(r.lp.failed_actions, 0);
}

// ------------------------------------------------------------------ infrastructure

TEST(spsc_queue_preserves_order_across_threads) {
    static util::SpscQueue<std::uint64_t, 256> q;
    constexpr std::uint64_t n = 500'000;
    std::thread producer([] {
        for (std::uint64_t i = 0; i < n; ++i)
            while (!q.try_push(i)) {
            }
    });
    std::uint64_t expect = 0;
    bool ok = true;
    while (expect < n) {
        if (auto v = q.try_pop()) {
            ok = ok && *v == expect;
            ++expect;
        }
    }
    producer.join();
    CHECK(ok);
    CHECK(!q.try_pop().has_value());
}

TEST(latency_histogram_quantiles) {
    util::LatencyHistogram h;
    for (std::uint64_t i = 1; i <= 10'000; ++i) h.record(i);
    CHECK_EQ(h.count(), std::uint64_t{10'000});
    CHECK_NEAR(static_cast<double>(h.quantile(0.5)), 5000.0, 5000.0 * 0.04);
    CHECK_NEAR(static_cast<double>(h.quantile(0.99)), 9900.0, 9900.0 * 0.04);
    CHECK(h.quantile(1.0) >= 10'000);
}
