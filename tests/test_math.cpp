// SPDX-License-Identifier: MIT
// Golden-vector tests: the C++ math must agree bit for bit with tools/uniswap_ref.py,
// an independent arbitrary-precision Python port of the Solidity libraries.
#include <fstream>
#include <sstream>
#include <string>

#include "test_framework.hpp"
#include "tidepool/amm/math.hpp"

using namespace tidepool;
using namespace tidepool::amm;

namespace {
U256 hx(const std::string& s) { return U256::from_string("0x" + s); }
std::ifstream open_vectors(const char* name) {
    std::ifstream f(std::string(TIDEPOOL_TEST_DATA) + "/" + name);
    if (!f) TT_FAIL(std::string("missing vector file ") + name + " (run tools/uniswap_ref.py)");
    return f;
}
}  // namespace

TEST(u256_basic_arithmetic) {
    const U256 a = U256::from_string("115792089237316195423570985008687907853269984665640564039457584007913129639935");
    CHECK_EQ(a, U256::max());
    CHECK_EQ(a + U256{1}, U256{0});  // wraps
    CHECK_EQ(U256{0} - U256{1}, U256::max());
    CHECK_EQ((U256{1} << 200) >> 200, U256{1});
    CHECK_EQ(U256::from_string("0xdeadbeef").to_string(), std::string("3735928559"));
    CHECK_EQ(U256::from_string("123456789012345678901234567890").to_string(),
             std::string("123456789012345678901234567890"));
    CHECK_EQ(U256::pow2(255).bit_length(), 256u);
    CHECK_EQ(U256::from_string("1000000000000000000000") / U256{7},
             U256::from_string("142857142857142857142"));
    CHECK_THROWS(U256{1} / U256{0});
}

TEST(u256_mul_div_matches_reference) {
    auto f = open_vectors("mul_div.txt");
    std::string a, b, d, q, qu;
    int n = 0;
    while (f >> a >> b >> d >> q >> qu) {
        CHECK_EQ(mul_div(hx(a), hx(b), hx(d)), hx(q));
        CHECK_EQ(mul_div_up(hx(a), hx(b), hx(d)), hx(qu));
        ++n;
    }
    CHECK(n == 3000);
}

TEST(mul_div_overflow_reverts) {
    CHECK_THROWS(mul_div(U256::max(), U256::max(), U256{1}));
    CHECK_THROWS(mul_div(U256{1}, U256{1}, U256{0}));
    // max*max/max == max exactly (the 512-bit path)
    CHECK_EQ(mul_div(U256::max(), U256::max(), U256::max()), U256::max());
}

TEST(tick_math_bounds) {
    CHECK_EQ(get_sqrt_ratio_at_tick(kMinTick), kMinSqrtRatio);
    CHECK_EQ(get_sqrt_ratio_at_tick(kMaxTick), kMaxSqrtRatio);
    CHECK_EQ(get_sqrt_ratio_at_tick(0), kQ96);
    CHECK_THROWS(get_sqrt_ratio_at_tick(kMaxTick + 1));
    CHECK_THROWS(get_sqrt_ratio_at_tick(kMinTick - 1));
    CHECK_EQ(get_tick_at_sqrt_ratio(kMinSqrtRatio), kMinTick);
    CHECK_EQ(get_tick_at_sqrt_ratio(kMaxSqrtRatio - U256{1}), kMaxTick - 1);
    CHECK_THROWS(get_tick_at_sqrt_ratio(kMaxSqrtRatio));
}

TEST(tick_math_matches_reference) {
    auto f = open_vectors("tick_math.txt");
    std::string line;
    int n = 0;
    while (std::getline(f, line)) {
        std::istringstream is(line);
        if (line[0] == 'P') {
            std::string tag, p;
            int t;
            is >> tag >> p >> t;
            CHECK_EQ(get_tick_at_sqrt_ratio(hx(p)), t);
        } else {
            int t;
            std::string r;
            is >> t >> r;
            CHECK_EQ(get_sqrt_ratio_at_tick(t), hx(r));
            if (t < kMaxTick) CHECK_EQ(get_tick_at_sqrt_ratio(hx(r)), t);
        }
        ++n;
    }
    CHECK(n > 3000);
}

TEST(amount_deltas_match_reference) {
    auto f = open_vectors("deltas.txt");
    std::string a, b, l, a0d, a0u, a1d, a1u;
    int n = 0;
    while (f >> a >> b >> l >> a0d >> a0u >> a1d >> a1u) {
        const u128 liq = hx(l).as_u128();
        CHECK_EQ(get_amount0_delta(hx(a), hx(b), liq, false), hx(a0d));
        CHECK_EQ(get_amount0_delta(hx(a), hx(b), liq, true), hx(a0u));
        CHECK_EQ(get_amount1_delta(hx(a), hx(b), liq, false), hx(a1d));
        CHECK_EQ(get_amount1_delta(hx(a), hx(b), liq, true), hx(a1u));
        ++n;
    }
    CHECK(n == 3000);
}

TEST(swap_step_matches_reference) {
    auto f = open_vectors("swap_step.txt");
    std::string cur, tgt, liq, rem, nxt, in, out, fee_amt;
    std::uint32_t fee;
    int n = 0;
    while (f >> cur >> tgt >> liq >> rem >> fee >> nxt >> in >> out >> fee_amt) {
        const AmountSpecified spec{hx(rem.substr(1)), rem[0] == '+'};
        const SwapStep s = compute_swap_step(hx(cur), hx(tgt), hx(liq).as_u128(), spec, fee);
        CHECK_EQ(s.sqrt_price_next, hx(nxt));
        CHECK_EQ(s.amount_in, hx(in));
        CHECK_EQ(s.amount_out, hx(out));
        CHECK_EQ(s.fee_amount, hx(fee_amt));
        ++n;
    }
    CHECK(n == 4000);
}

TEST(swap_step_uniswap_spec_case) {
    // SwapMath.spec.ts: "exact amount in that gets capped at price target in one for zero".
    const U256 price = kQ96;                                       // encodePriceSqrt(1, 1)
    const U256 target = U256::from_string("79623317895830914510639640423");  // encodePriceSqrt(101, 100)
    const SwapStep s = compute_swap_step(price, target, u128(2'000'000'000'000'000'000ULL),
                                         {U256{1'000'000'000'000'000'000ULL}, true}, 600);
    CHECK_EQ(s.amount_in, U256::from_string("9975124224178055"));
    CHECK_EQ(s.fee_amount, U256::from_string("5988667735148"));
    CHECK_EQ(s.amount_out, U256::from_string("9925619580021728"));
    CHECK_EQ(s.sqrt_price_next, target);
}

TEST(liquidity_amounts_round_trip) {
    const U256 cur = get_sqrt_ratio_at_tick(-195000);
    const U256 lo = get_sqrt_ratio_at_tick(-196020), hi = get_sqrt_ratio_at_tick(-193980);
    const U256 a0 = U256::from_string("10000000000000000000");  // 10 ETH
    const U256 a1 = U256::from_string("30000000000");           // 30,000 USDC
    const u128 L = get_liquidity_for_amounts(cur, lo, hi, a0, a1);
    CHECK(L > 0);
    const Amounts back = get_amounts_for_liquidity(cur, lo, hi, L);
    CHECK(back.amount0 <= a0);
    CHECK(back.amount1 <= a1);
    // one side is (nearly) fully used: the binding constraint
    const bool tight0 = (a0 - back.amount0) < U256{1'000'000'000'000ULL};
    const bool tight1 = (a1 - back.amount1) < U256{1000};
    CHECK(tight0 || tight1);
}

TEST(price_conversions) {
    const U256 sp = sqrt_price_x96_from_price(3000.0L, 18, 6);
    CHECK_NEAR(price_from_sqrt_price_x96(sp, 18, 6), 3000.0, 1e-9);
    const int t = get_tick_at_sqrt_ratio(sp);
    CHECK(price_at_tick(t, 18, 6) <= 3000.0L);
    CHECK(price_at_tick(t + 1, 18, 6) > 3000.0L);
    CHECK_EQ(floor_to_spacing(-195001, 60), -195060);
    CHECK_EQ(floor_to_spacing(120, 60), 120);
}
