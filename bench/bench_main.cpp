// SPDX-License-Identifier: MIT
// Microbenchmarks for the hot paths. Each case runs in batches for a fixed time and
// reports the median batch's ns/op (robust to a noisy neighbour or a preemption).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "tidepool/core/units.hpp"
#include "tidepool/exec/mev.hpp"
#include "tidepool/sim/backtest.hpp"
#include "tidepool/strategy/arbitrage.hpp"
#include "tidepool/util/spsc_queue.hpp"

using namespace tidepool;
using namespace tidepool::amm;

namespace {

template <class T>
inline void do_not_optimize(const T& v) {
    asm volatile("" : : "r,m"(v) : "memory");
}

double bench(const char* name, const std::function<void()>& fn, double seconds = 0.25) {
    using clk = std::chrono::steady_clock;
    // calibrate a batch to ~1 ms
    std::size_t batch = 1;
    for (;;) {
        const auto t0 = clk::now();
        for (std::size_t i = 0; i < batch; ++i) fn();
        if (std::chrono::duration<double>(clk::now() - t0).count() > 1e-3 || batch > (1u << 26)) break;
        batch *= 2;
    }
    std::vector<double> per_op;
    const auto end = clk::now() + std::chrono::duration<double>(seconds);
    while (clk::now() < end || per_op.size() < 5) {
        const auto t0 = clk::now();
        for (std::size_t i = 0; i < batch; ++i) fn();
        per_op.push_back(std::chrono::duration<double, std::nano>(clk::now() - t0).count() / static_cast<double>(batch));
    }
    std::nth_element(per_op.begin(), per_op.begin() + static_cast<long>(per_op.size() / 2), per_op.end());
    const double med = per_op[per_op.size() / 2];
    if (med >= 1e6) std::printf("%-52s %10.2f ms/op\n", name, med / 1e6);
    else if (med >= 1e3) std::printf("%-52s %10.2f us/op\n", name, med / 1e3);
    else std::printf("%-52s %10.1f ns/op\n", name, med);
    return med;
}

Pool deep_pool(int extra_positions) {
    Pool pool({500, 10, 18, 6}, sqrt_price_x96_from_price(3000.0L, 18, 6));
    auto mint = [&](std::uint64_t owner, int lo, int hi, double usd) {
        const u128 L = get_liquidity_for_amounts(pool.sqrt_price(), get_sqrt_ratio_at_tick(lo),
                                                 get_sqrt_ratio_at_tick(hi), to_raw(usd / 2 / 3000, 18),
                                                 to_raw(usd / 2, 6));
        pool.mint(owner, lo, hi, L);
    };
    mint(1, -887270, 887270, 40e6);
    mint(2, floor_to_spacing(pool.tick() - 953, 10), floor_to_spacing(pool.tick() + 953, 10), 60e6);
    // a ladder of small positions every 20 ticks: swaps cross many initialised ticks
    for (int i = 0; i < extra_positions; ++i) {
        const int c = floor_to_spacing(pool.tick(), 10) + (i - extra_positions / 2) * 20;
        mint(static_cast<std::uint64_t>(10 + i), c - 10, c + 10, 20e3);
    }
    return pool;
}

}  // namespace

int main(int argc, char** argv) {
    const bool quick = argc > 1 && !std::strcmp(argv[1], "--quick");
    const double secs = quick ? 0.05 : 0.25;
    std::printf("tidepool microbenchmarks (median of batches)\n\n");

    // ---- integer core ----
    const U256 a = U256::from_string("0x1d6329f1c35ca4bfabb9f5610000000000000000000000");
    const U256 b = U256::from_string("0xfffcb933bd6fad37aa2d162d1a594001");
    const U256 d = U256::from_string("0x3b9aca000000000000000000000000000000000000000001");
    bench("U256 mul_div (512-bit intermediate)", [&] { do_not_optimize(mul_div(a, b, d)); }, secs);
    int t = -195000;
    bench("TickMath get_sqrt_ratio_at_tick", [&] {
        do_not_optimize(get_sqrt_ratio_at_tick(t));
        t = t == -195000 ? -195123 : -195000;
    }, secs);
    const U256 sp = get_sqrt_ratio_at_tick(-195040) + U256{123456789};
    bench("TickMath get_tick_at_sqrt_ratio", [&] { do_not_optimize(get_tick_at_sqrt_ratio(sp)); }, secs);
    const U256 cur = get_sqrt_ratio_at_tick(-195000), tgt = get_sqrt_ratio_at_tick(-195600);
    bench("SwapMath compute_swap_step (exact in)", [&] {
        do_not_optimize(compute_swap_step(cur, tgt, u128(1) << 70, {U256{1'000'000'000'000'000'000ULL}, true}, 500));
    }, secs);

    // ---- pool ----
    Pool pool = deep_pool(0);
    const SwapParams small{false, {to_raw(10'000, 6), true}, std::nullopt};
    bench("Pool::quote $10k (no tick crossed)", [&] { do_not_optimize(pool.quote(small)); }, secs);
    Pool ladder = deep_pool(200);
    const SwapParams big{false, {to_raw(5'000'000, 6), true}, std::nullopt};
    const auto crossed = ladder.quote(big).ticks_crossed;
    char label[96];
    std::snprintf(label, sizeof label, "Pool::quote $5M (crosses %d initialised ticks)", crossed);
    bench(label, [&] { do_not_optimize(ladder.quote(big)); }, secs);
    bench("Pool::swap $10k + swap back (state commit)", [&] {
        const auto r = pool.swap(small);
        do_not_optimize(pool.swap(SwapParams{true, {r.amount_out, true}, std::nullopt}));
    }, secs);

    std::printf("%-52s %10.2f (drift from round trips)\n", "  pool price after the commit benchmark", static_cast<double>(pool.price()));

    // ---- strategy (fresh pool: the commit benchmark above moves the price) ----
    pool = deep_pool(0);
    sim::MarketParams mp;
    mp.initial_price = 3000 * 1.002;  // 20 bps dislocation
    const sim::CexMarket mkt(mp, 1);
    const sim::CexBook book = mkt.book();
    const strategy::Arbitrageur arb;
    bench("Arbitrageur::find (20 bp gap, full sizing)", [&] { do_not_optimize(arb.find(pool, book, 5.0)); }, secs);
    mp.initial_price = 3000 * 1.0004;
    const sim::CexMarket calm(mp, 1);
    const sim::CexBook calm_book = calm.book();
    bench("Arbitrageur::find (4 bp gap, inside band)", [&] { do_not_optimize(arb.find(pool, calm_book, 5.0)); }, secs);
    const SwapParams victim{false, {to_raw(750'000, 6), true}, std::nullopt};
    const U256 min_out = U256::from_long_double(pool.quote(victim).amount_out.to_long_double() * 0.995L);
    bench("max_sandwich ($750k victim, 50 bps)", [&] {
        do_not_optimize(exec::max_sandwich(pool, victim, min_out, 1e-6, 3000 / 1e18, 5.0));
    }, secs);

    // ---- infrastructure ----
    static util::SpscQueue<std::uint64_t, 1024> q;
    std::uint64_t x = 0;
    bench("SpscQueue push+pop (same thread)", [&] {
        q.try_push(x++);
        do_not_optimize(q.try_pop());
    }, secs);

    // ---- end to end ----
    sim::BacktestConfig cfg;
    cfg.days = quick ? 0.05 : 0.25;
    cfg.arb_enabled = true;
    const auto r = sim::run_backtest(cfg);
    std::printf("\n%-52s %10.0f blocks/s (%.2f s for %llu blocks, LP + arb desk + MEV routing)\n",
                "backtest throughput", static_cast<double>(r.blocks) / r.wall_seconds, r.wall_seconds,
                static_cast<unsigned long long>(r.blocks));
    return 0;
}
