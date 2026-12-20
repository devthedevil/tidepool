// SPDX-License-Identifier: MIT
#include <random>
#include <vector>

#include "test_framework.hpp"
#include "tidepool/amm/pool.hpp"

using namespace tidepool;
using namespace tidepool::amm;

namespace {
constexpr int kFullLo = -887220, kFullHi = 887220;  // full range on spacing 60
const U256 E18{1'000'000'000'000'000'000ULL};
U256 dec(const char* s) { return U256::from_string(s); }

Pool unit_pool(u128 liquidity = u128(2'000'000'000'000'000'000ULL)) {
    Pool p({3000, 60, 18, 18}, kQ96);  // price 1.0
    p.mint(1, kFullLo, kFullHi, liquidity);
    return p;
}
}  // namespace

TEST(pool_exact_in_matches_reference) {
    Pool p = unit_pool();
    const SwapResult r = p.swap({true, {dec("100000000000000000"), true}, std::nullopt});
    // Values from tools/uniswap_ref.py (independent Python port).
    CHECK_EQ(r.amount_in, dec("100000000000000000"));
    CHECK_EQ(r.amount_out, dec("94965947516311854"));
    CHECK_EQ(r.fee_paid, dec("300000000000000"));
    CHECK_EQ(p.sqrt_price(), dec("75466173752692610938271134292"));
    CHECK_EQ(p.tick(), -973);
    CHECK_EQ(r.steps, 2);  // zero-length step at tick 0, as on-chain
}

TEST(pool_exact_out_matches_reference) {
    Pool p = unit_pool();
    const SwapResult r = p.swap({true, {dec("100000000000000000"), false}, std::nullopt});
    CHECK_EQ(r.amount_out, dec("100000000000000000"));
    CHECK_EQ(r.amount_in, dec("105263157894736843") + dec("316739692762499"));
    CHECK_EQ(p.sqrt_price(), dec("75266754388551120713866752819"));
}

TEST(pool_quote_is_pure_and_equals_swap) {
    Pool p = unit_pool();
    p.mint(2, -600, 600, u128(5'000'000'000'000'000'000ULL));
    const SwapParams params{false, {dec("3000000000000000000"), true}, std::nullopt};
    const U256 before = p.sqrt_price();
    const SwapResult q = p.quote(params);
    CHECK_EQ(p.sqrt_price(), before);
    const SwapResult s = p.swap(params);
    CHECK_EQ(q.amount_in, s.amount_in);
    CHECK_EQ(q.amount_out, s.amount_out);
    CHECK_EQ(q.sqrt_price_after, s.sqrt_price_after);
    CHECK_EQ(q.ticks_crossed, s.ticks_crossed);
    CHECK(s.ticks_crossed >= 1);  // crossed the 600 boundary
}

TEST(pool_round_trip_never_profits) {
    Pool p = unit_pool();
    p.mint(2, -1200, 1200, u128(9'000'000'000'000'000'000ULL));
    const U256 in0{5'000'000'000'000'000'000ULL};
    const SwapResult a = p.swap({true, {in0, true}, std::nullopt});
    const SwapResult b = p.swap({false, {a.amount_out, true}, std::nullopt});
    CHECK(b.amount_out < in0);  // fees + rounding always favour the pool
}

TEST(pool_sqrt_price_limit_stops_swap) {
    Pool p = unit_pool();
    const U256 limit = get_sqrt_ratio_at_tick(-100);
    const SwapResult r = p.swap({true, {E18 * U256{1000}, true}, limit});
    CHECK_EQ(p.sqrt_price(), limit);
    CHECK(r.amount_in < E18 * U256{1000});  // partially filled
    CHECK_THROWS(p.swap({true, {E18, true}, get_sqrt_ratio_at_tick(50)}));  // wrong side: SPL
}

TEST(pool_fees_accrue_to_in_range_lp) {
    Pool p({3000, 60, 18, 18}, kQ96);
    p.mint(1, -600, 600, u128(10'000'000'000'000'000'000ULL));
    p.mint(2, -600, 600, u128(30) * 1'000'000'000'000'000'000ULL);  // 3x the liquidity
    p.mint(3, 1200, 2400, u128(10'000'000'000'000'000'000ULL)); // out of range
    const SwapResult r = p.swap({true, {E18, true}, std::nullopt});
    const Amounts f1 = p.uncollected_fees(1, -600, 600);
    const Amounts f2 = p.uncollected_fees(2, -600, 600);
    const Amounts f3 = p.uncollected_fees(3, 1200, 2400);
    CHECK(f3.amount0.is_zero());
    // LP2 earns 3x LP1, and together they earn the whole fee (minus <= 2 wei rounding).
    CHECK_NEAR(f2.amount0.to_double() / f1.amount0.to_double(), 3.0, 1e-12);
    const U256 total = f1.amount0 + f2.amount0;
    CHECK(total <= r.fee_paid);
    CHECK(r.fee_paid - total <= U256{2});
}

TEST(pool_out_of_range_position_earns_nothing_while_outside) {
    Pool p = unit_pool();
    p.mint(7, 600, 1200, u128(1'000'000'000'000'000'000ULL));
    p.swap({true, {E18, true}, std::nullopt});  // price moves down, away from [600,1200)
    const Amounts f = p.uncollected_fees(7, 600, 1200);
    CHECK(f.amount0.is_zero());
    CHECK(f.amount1.is_zero());
    // Single-sided: below the range it holds only token0.
    const Amounts pa = p.position_amounts(7, 600, 1200);
    CHECK(pa.amount1.is_zero());
    CHECK(!pa.amount0.is_zero());
}

TEST(pool_mint_burn_collect_round_trip) {
    Pool p = unit_pool();
    const u128 L = u128(3'000'000'000'000'000'000ULL);
    const Amounts paid = p.mint(9, -120, 240, L);
    const Amounts back = p.burn(9, -120, 240, L);
    CHECK(back.amount0 <= paid.amount0);  // round down on exit, up on entry
    CHECK(back.amount1 <= paid.amount1);
    CHECK(paid.amount0 - back.amount0 <= U256{1});
    const Amounts got = p.collect(9, -120, 240);
    CHECK_EQ(got.amount0, back.amount0);
    CHECK(p.position(9, -120, 240) == nullptr);  // fully cleaned up
    CHECK_THROWS(p.burn(9, -120, 240, 1));       // nothing left to burn
}

TEST(pool_failed_call_leaves_state_untouched) {
    Pool p = unit_pool();
    p.mint(4, -60, 60, 1000);
    const auto ticks_before = p.initialized_ticks();
    CHECK_THROWS(p.burn(4, -60, 60, 1001));  // more than owned
    CHECK_EQ(p.initialized_ticks(), ticks_before);
    CHECK(p.position(4, -60, 60)->liquidity == 1000);
    CHECK_THROWS(p.mint(5, -61, 60, 1000));  // not on spacing
    CHECK_THROWS(p.mint(5, 60, -60, 1000));  // inverted range
}

TEST(pool_tick_bitmap_word_semantics) {
    Pool p({3000, 60, 18, 18}, kQ96);
    p.mint(1, -120, 180, 1000);
    // Search downward from tick 200 finds 180; upward from 0 finds 180; from 181 the word end.
    CHECK_EQ(p.next_initialized_tick_within_one_word(200, true).first, 180);
    CHECK(p.next_initialized_tick_within_one_word(200, true).second);
    CHECK_EQ(p.next_initialized_tick_within_one_word(0, false).first, 180);
    const auto up = p.next_initialized_tick_within_one_word(181, false);
    CHECK(!up.second);
    CHECK_EQ(up.first, 255 * 60);  // compressed 3 -> word end 255
    const auto down = p.next_initialized_tick_within_one_word(-121, true);
    CHECK(!down.second);
    CHECK_EQ(down.first, -256 * 60);
}

TEST(pool_fuzz_invariants) {
    // Random mint/burn/swap/collect sequences. Invariants:
    //  * the pool never pays out more than it holds (checked_sub throws otherwise)
    //  * active liquidity always equals the sum of in-range positions
    //  * after everyone exits, only rounding dust remains
    std::mt19937_64 rng(12345);
    Pool p({500, 10, 18, 18}, get_sqrt_ratio_at_tick(37));
    struct Pos { std::uint64_t owner; int lo, hi; u128 liq; };
    std::vector<Pos> live;
    std::uniform_int_distribution<int> tick_d(-400, 400);
    for (int step = 0; step < 4000; ++step) {
        const int op = static_cast<int>(rng() % 10);
        try {
            if (op < 3 || live.empty()) {
                int a = tick_d(rng) * 10, b = tick_d(rng) * 10;
                if (a == b) continue;
                if (a > b) std::swap(a, b);
                const u128 liq = u128(1 + rng() % 1'000'000'000'000ULL) * 1'000'000ULL;
                const auto owner = static_cast<std::uint64_t>(live.size() + 100);
                p.mint(owner, a, b, liq);
                live.push_back({owner, a, b, liq});
            } else if (op < 8) {
                const bool zfo = rng() & 1;
                const U256 amt{1 + rng() % 5'000'000'000'000'000ULL};
                p.swap({zfo, {amt, (rng() & 1) != 0}, std::nullopt});
            } else {
                const std::size_t i = rng() % live.size();
                p.burn(live[i].owner, live[i].lo, live[i].hi, live[i].liq);
                p.collect(live[i].owner, live[i].lo, live[i].hi);
                live.erase(live.begin() + static_cast<long>(i));
            }
        } catch (const Revert&) {
            // e.g. a swap that exhausts liquidity hits the price bound; that is fine
        }
        u128 active = 0;
        for (const auto& q : live)
            if (q.lo <= p.tick() && p.tick() < q.hi) active += q.liq;
        CHECK(active == p.liquidity());
    }
    for (const auto& q : live) {
        p.burn(q.owner, q.lo, q.hi, q.liq);
        p.collect(q.owner, q.lo, q.hi);
    }
    CHECK(p.liquidity() == 0);
    CHECK_EQ(p.initialized_ticks(), std::size_t{0});
    // Rounding always favours the pool, so it keeps a little dust and never goes negative.
    CHECK(p.balance0() < U256{100000});
    CHECK(p.balance1() < U256{100000});
}
