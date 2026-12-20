// SPDX-License-Identifier: MIT
// tidepool_live_engine: the event-driven runtime shape of the arb engine, measured.
//
//   feed thread ──SPSC──▶ strategy thread ──SPSC──▶ order gateway thread
//   (CEX ticks,           (local pool replica,       (pre-trade risk,
//    DEX swap events)      no-arb band check,          order acks)
//                          sizing on a cross)
//
// Every event is timestamped when published; the strategy thread records event-to-decision
// latency and the gateway records decision-to-risk-ack latency. Threads busy-poll (no
// locks, no syscalls, no allocation on the hot path).
//
//   tidepool_live_engine [--events N] [--rate EVENTS_PER_SEC] [--pin]
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

#include "tidepool/core/units.hpp"
#include "tidepool/risk/risk_engine.hpp"
#include "tidepool/sim/market.hpp"
#include "tidepool/strategy/arbitrage.hpp"
#include "tidepool/util/latency.hpp"
#include "tidepool/util/spsc_queue.hpp"

using namespace tidepool;
using namespace tidepool::amm;

namespace {

struct Event {
    enum Kind : std::uint8_t { CexQuote, DexSwap, Stop } kind;
    bool zero_for_one;
    double bid, ask;       // CexQuote
    double amount_human;   // DexSwap input (token0 if zero_for_one else token1)
    std::uint64_t seq;
    std::uint64_t published_ns;
};

struct Order {
    std::uint64_t seq;
    std::uint64_t decided_ns;
    bool zero_for_one;
    double notional_usd;
    double net_usd;
    double ref_price;
    bool stop;
};

void pin(std::thread& t, int cpu) {
#ifdef __linux__
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu % static_cast<int>(std::thread::hardware_concurrency()), &set);
    pthread_setaffinity_np(t.native_handle(), sizeof(set), &set);
#else
    (void)t;
    (void)cpu;
#endif
}

Pool make_pool(double price) {
    Pool pool({500, 10, 18, 6}, sqrt_price_x96_from_price(price, 18, 6));
    auto mint = [&](std::uint64_t owner, int lo, int hi, double usd) {
        const u128 L = get_liquidity_for_amounts(pool.sqrt_price(), get_sqrt_ratio_at_tick(lo),
                                                 get_sqrt_ratio_at_tick(hi), to_raw(usd / 2 / price, 18),
                                                 to_raw(usd / 2, 6));
        pool.mint(owner, lo, hi, L);
    };
    mint(1, -887270, 887270, 40e6);
    const int band = 953;  // ~10%
    mint(2, floor_to_spacing(pool.tick() - band, 10), floor_to_spacing(pool.tick() + band, 10), 60e6);
    return pool;
}

sim::CexBook book_from_touch(double bid, double ask) {
    sim::CexBook b;
    double size = 5.0;
    for (int i = 0; i < 10; ++i) {
        b.bids.push_back({bid * (1.0 - i * 1e-4), size});
        b.asks.push_back({ask * (1.0 + i * 1e-4), size});
        size *= 1.35;
    }
    return b;
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t n_events = 200'000;
    double rate = 50'000;  // events per second
    bool do_pin = false;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--events") && i + 1 < argc) n_events = std::stoull(argv[++i]);
        else if (!std::strcmp(argv[i], "--rate") && i + 1 < argc) rate = std::stod(argv[++i]);
        else if (!std::strcmp(argv[i], "--pin")) do_pin = true;
        else {
            std::fprintf(stderr, "usage: %s [--events N] [--rate EVENTS_PER_SEC] [--pin]\n", argv[0]);
            return 2;
        }
    }

    static util::SpscQueue<Event, 1 << 16> md_q;
    static util::SpscQueue<Order, 1 << 12> order_q;
    std::atomic<bool> engine_done{false};

    util::LatencyHistogram h_event, h_process, h_decision, h_sizing, h_risk;
    std::uint64_t opportunities = 0, swaps_applied = 0, dropped = 0;
    std::uint64_t accepted = 0, rejected = 0;

    // ---- feed: synthetic CEX quotes (jump diffusion, 20 ms steps) and DEX swap events ----
    std::thread feed([&] {
        sim::MarketParams mp;
        sim::CexMarket mkt(mp, 42);
        sim::Rng rng(7);
        const auto gap_ns = static_cast<std::uint64_t>(1e9 / rate);
        std::uint64_t next = util::now_ns();
        for (std::uint64_t s = 0; s < n_events; ++s) {
            while (util::now_ns() < next) {
            }
            next += gap_ns;
            Event e{};
            e.seq = s;
            if (rng.bernoulli(0.15)) {  // on-chain swap seen in a block / mempool feed
                e.kind = Event::DexSwap;
                e.zero_for_one = rng.bernoulli(0.5);
                const double usd = rng.lognormal(std::log(5000.0), 1.2);
                e.amount_human = e.zero_for_one ? usd / mkt.mid() : usd;
            } else {
                mkt.step(0.02);
                const sim::CexBook b = mkt.book();
                e.kind = Event::CexQuote;
                e.bid = b.best_bid();
                e.ask = b.best_ask();
            }
            e.published_ns = util::now_ns();
            if (!md_q.try_push(e)) ++dropped;
        }
        Event stop{};
        stop.kind = Event::Stop;
        while (!md_q.try_push(stop)) {
        }
    });

    // ---- strategy: local pool replica + arbitrage decisions ----
    std::thread engine([&] {
        Pool pool = make_pool(3000.0);
        const strategy::Arbitrageur arb({2.0, 10.0, 2'000'000, 24});
        const double f_lp = 500 / 1e6, f_cex = 2e-4;
        const double gas_usd = 6.0;
        for (;;) {
            auto ev = md_q.try_pop();
            if (!ev) continue;
            if (ev->kind == Event::Stop) break;
            const std::uint64_t t_deq = util::now_ns();
            if (ev->kind == Event::DexSwap) {
                const U256 amt = ev->zero_for_one ? to_raw(ev->amount_human, 18) : to_raw(ev->amount_human, 6);
                try {
                    pool.swap(SwapParams{ev->zero_for_one, {amt, true}, std::nullopt});
                    ++swaps_applied;
                } catch (const Revert&) {
                }
                const std::uint64_t t_done = util::now_ns();
                h_process.record(t_done - t_deq);
                h_event.record(t_done - ev->published_ns);
                continue;
            }
            // Fast path: is the pool outside the no-arbitrage band at all? (one double compare)
            const double p = static_cast<double>(pool.price());
            const bool cross = p / (1 - f_lp) < ev->bid * (1 - f_cex) || p * (1 - f_lp) > ev->ask * (1 + f_cex);
            if (!cross) {
                const std::uint64_t t_done = util::now_ns();
                h_process.record(t_done - t_deq);
                h_event.record(t_done - ev->published_ns);
                continue;
            }
            const std::uint64_t t0 = util::now_ns();
            const auto q = arb.find(pool, book_from_touch(ev->bid, ev->ask), gas_usd);
            const std::uint64_t t1 = util::now_ns();
            h_sizing.record(t1 - t0);
            h_process.record(t1 - t_deq);
            h_event.record(t1 - ev->published_ns);
            if (!q) continue;
            ++opportunities;
            h_decision.record(t1 - ev->published_ns);
            Order o{ev->seq, t1, q->zero_for_one, q->dex_quote_usd, q->net_usd, 0.5 * (ev->bid + ev->ask), false};
            while (!order_q.try_push(o)) {
            }
            // Assume our order lands (as in a private bundle): apply it to the replica so the
            // next quote is evaluated against the post-trade state.
            try {
                pool.swap(SwapParams{q->zero_for_one, {q->amount_in, true}, std::nullopt});
            } catch (const Revert&) {
            }
        }
        Order stop{};
        stop.stop = true;
        while (!order_q.try_push(stop)) {
        }
        engine_done = true;
    });

    // ---- gateway: pre-trade risk on every order ----
    std::thread gateway([&] {
        risk::RiskEngine risk;
        std::uint64_t block = 0;
        for (;;) {
            auto o = order_q.try_pop();
            if (!o) {
                std::this_thread::yield();
                continue;
            }
            if (o->stop) break;
            risk.on_block(++block);
            const auto d = risk.check({risk::Venue::Dex, o->notional_usd, 0.0, o->ref_price, 0.0, 20.0, false});
            h_risk.record(util::now_ns() - o->decided_ns);
            d.accepted ? ++accepted : ++rejected;
        }
    });

    if (do_pin) {
        pin(feed, 0);
        pin(engine, 1);
        pin(gateway, 2);
    }
    feed.join();
    engine.join();
    gateway.join();

    std::printf("tidepool live engine: %llu events at %.0f/s (%llu dropped), %llu DEX swaps applied\n",
                static_cast<unsigned long long>(n_events), rate, static_cast<unsigned long long>(dropped),
                static_cast<unsigned long long>(swaps_applied));
    if (std::thread::hardware_concurrency() < 4)
        std::printf("note: %u hardware threads for 3 busy-polling threads; queueing latency here is\n"
                    "      dominated by preemption. Use >= 4 cores with --pin for representative tails.\n",
                    std::thread::hardware_concurrency());
    std::printf("opportunities: %llu; risk accepted %llu, rejected %llu\n\n",
                static_cast<unsigned long long>(opportunities), static_cast<unsigned long long>(accepted),
                static_cast<unsigned long long>(rejected));
    h_process.print("engine processing per event");
    h_event.print("event -> processed (incl. queueing)");
    h_sizing.print("arb sizing (on a band cross)");
    h_decision.print("event -> order decision");
    h_risk.print("decision -> risk ack (gateway)");
    return 0;
}
