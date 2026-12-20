// SPDX-License-Identifier: MIT
#include "tidepool/amm/pool.hpp"

namespace tidepool::amm {
namespace {

i128 checked_add_i128(i128 a, i128 b) {
    i128 r;
    if (__builtin_add_overflow(a, b, &r)) throw Revert("int128 overflow");
    return r;
}
i128 checked_sub_i128(i128 a, i128 b) {
    i128 r;
    if (__builtin_sub_overflow(a, b, &r)) throw Revert("int128 overflow");
    return r;
}

// Tick.tickSpacingToMaxLiquidityPerTick
u128 max_liquidity_per_tick_for(int spacing) {
    const int min_tick = (kMinTick / spacing) * spacing;
    const int max_tick = (kMaxTick / spacing) * spacing;
    const auto num_ticks = static_cast<u128>((max_tick - min_tick) / spacing + 1);
    return ~u128(0) / num_ticks;
}

}  // namespace

Pool::Pool(PoolConfig cfg, const U256& sqrt_price_x96)
    : cfg_(cfg),
      sqrt_price_(sqrt_price_x96),
      tick_(get_tick_at_sqrt_ratio(sqrt_price_x96)),
      max_liquidity_per_tick_(max_liquidity_per_tick_for(cfg.tick_spacing)) {
    if (cfg.tick_spacing <= 0 || cfg.tick_spacing > 16384) throw Revert("bad tick spacing");
    if (cfg.fee_pips >= kFeeDenominator) throw Revert("bad fee");
}

long double Pool::price() const {
    return price_from_sqrt_price_x96(sqrt_price_, cfg_.decimals0, cfg_.decimals1);
}

void Pool::check_ticks(int tick_lower, int tick_upper) const {
    if (tick_lower >= tick_upper) throw Revert("TLU");
    if (tick_lower < kMinTick) throw Revert("TLM");
    if (tick_upper > kMaxTick) throw Revert("TUM");
    if (tick_lower % cfg_.tick_spacing != 0 || tick_upper % cfg_.tick_spacing != 0)
        throw Revert("tick not on spacing");
}

// ------------------------------------------------------------- tick bitmap

std::pair<int, bool> Pool::next_initialized_tick_within_one_word(int tick, bool lte) const {
    const int spacing = cfg_.tick_spacing;
    int compressed = tick / spacing;
    if (tick < 0 && tick % spacing != 0) --compressed;  // round towards negative infinity

    if (lte) {
        const int bit_pos = compressed & 0xFF;
        const int word_start = compressed - bit_pos;
        auto it = ticks_.upper_bound(compressed * spacing);
        if (it != ticks_.begin()) {
            --it;
            if (it->first >= word_start * spacing) return {it->first, true};
        }
        return {word_start * spacing, false};
    }
    const int c1 = compressed + 1;
    const int bit_pos = c1 & 0xFF;
    const int word_end = c1 + (0xFF - bit_pos);
    auto it = ticks_.lower_bound(c1 * spacing);
    if (it != ticks_.end() && it->first <= word_end * spacing) return {it->first, true};
    return {word_end * spacing, false};
}

// ------------------------------------------------------------- fee growth

std::pair<U256, U256> Pool::fee_growth_inside(int tick_lower, int tick_upper) const {
    static const TickInfo kEmpty{};
    auto lo_it = ticks_.find(tick_lower);
    auto hi_it = ticks_.find(tick_upper);
    const TickInfo& lower = lo_it == ticks_.end() ? kEmpty : lo_it->second;
    const TickInfo& upper = hi_it == ticks_.end() ? kEmpty : hi_it->second;

    U256 below0, below1, above0, above1;
    if (tick_ >= tick_lower) {
        below0 = lower.fee_growth_outside0;
        below1 = lower.fee_growth_outside1;
    } else {
        below0 = fee_growth_global0_ - lower.fee_growth_outside0;
        below1 = fee_growth_global1_ - lower.fee_growth_outside1;
    }
    if (tick_ < tick_upper) {
        above0 = upper.fee_growth_outside0;
        above1 = upper.fee_growth_outside1;
    } else {
        above0 = fee_growth_global0_ - upper.fee_growth_outside0;
        above1 = fee_growth_global1_ - upper.fee_growth_outside1;
    }
    return {fee_growth_global0_ - below0 - above0, fee_growth_global1_ - below1 - above1};
}

bool Pool::update_tick(int tick, i128 liquidity_delta, bool upper) {
    TickInfo& info = ticks_[tick];
    const u128 gross_before = info.liquidity_gross;
    const u128 gross_after = add_delta(gross_before, liquidity_delta);
    if (gross_after > max_liquidity_per_tick_) throw Revert("LO");

    const bool flipped = (gross_after == 0) != (gross_before == 0);
    if (gross_before == 0 && tick <= tick_) {
        // By convention, all growth before a tick was initialised happened below it.
        info.fee_growth_outside0 = fee_growth_global0_;
        info.fee_growth_outside1 = fee_growth_global1_;
    }
    info.liquidity_gross = gross_after;
    info.liquidity_net = upper ? checked_sub_i128(info.liquidity_net, liquidity_delta)
                               : checked_add_i128(info.liquidity_net, liquidity_delta);
    return flipped;
}

// ------------------------------------------------------------- positions

Amounts Pool::modify_position(Owner owner, int tick_lower, int tick_upper, i128 liquidity_delta,
                              Amounts* owed_out) {
    check_ticks(tick_lower, tick_upper);

    // Validate everything that can revert before mutating, so a failed call leaves the pool
    // untouched (the EVM gets this for free from transaction atomicity).
    {
        auto it = positions_.find({owner, tick_lower, tick_upper});
        const u128 current = it == positions_.end() ? 0 : it->second.liquidity;
        if (liquidity_delta == 0 && current == 0) throw Revert("NP");
        (void)add_delta(current, liquidity_delta);
        if (liquidity_delta > 0) {
            for (int t : {tick_lower, tick_upper}) {
                auto ti = ticks_.find(t);
                const u128 gross = ti == ticks_.end() ? 0 : ti->second.liquidity_gross;
                if (add_delta(gross, liquidity_delta) > max_liquidity_per_tick_) throw Revert("LO");
            }
        }
    }
    PositionInfo& pos = positions_[{owner, tick_lower, tick_upper}];

    bool flipped_lower = false, flipped_upper = false;
    if (liquidity_delta != 0) {
        flipped_lower = update_tick(tick_lower, liquidity_delta, false);
        flipped_upper = update_tick(tick_upper, liquidity_delta, true);
    }
    const auto [inside0, inside1] = fee_growth_inside(tick_lower, tick_upper);

    // Position.update
    if (liquidity_delta == 0 && pos.liquidity == 0) throw Revert("NP");
    const u128 liquidity_next = add_delta(pos.liquidity, liquidity_delta);
    const U256 liq = U256::from_u128(pos.liquidity);
    const U256 owed0 = mul_div(inside0 - pos.fee_growth_inside0_last, liq, kQ128);
    const U256 owed1 = mul_div(inside1 - pos.fee_growth_inside1_last, liq, kQ128);
    pos.liquidity = liquidity_next;
    pos.fee_growth_inside0_last = inside0;
    pos.fee_growth_inside1_last = inside1;
    pos.tokens_owed0 += owed0;
    pos.tokens_owed1 += owed1;
    if (owed_out) *owed_out = {owed0, owed1};

    if (liquidity_delta < 0) {
        if (flipped_lower) ticks_.erase(tick_lower);
        if (flipped_upper) ticks_.erase(tick_upper);
    }

    Amounts amounts;
    if (liquidity_delta == 0) return amounts;
    const bool add = liquidity_delta > 0;
    const u128 mag = add ? static_cast<u128>(liquidity_delta) : static_cast<u128>(-liquidity_delta);
    const U256 sa = get_sqrt_ratio_at_tick(tick_lower);
    const U256 sb = get_sqrt_ratio_at_tick(tick_upper);
    // Adding liquidity rounds the amounts owed to the pool up; removing rounds down.
    if (tick_ < tick_lower) {
        amounts.amount0 = get_amount0_delta(sa, sb, mag, add);
    } else if (tick_ < tick_upper) {
        amounts.amount0 = get_amount0_delta(sqrt_price_, sb, mag, add);
        amounts.amount1 = get_amount1_delta(sa, sqrt_price_, mag, add);
        liquidity_ = add_delta(liquidity_, liquidity_delta);
    } else {
        amounts.amount1 = get_amount1_delta(sa, sb, mag, add);
    }
    return amounts;
}

Amounts Pool::mint(Owner owner, int tick_lower, int tick_upper, u128 liquidity) {
    if (liquidity == 0) throw Revert("mint: zero liquidity");
    if (liquidity > static_cast<u128>(~(u128(1) << 127))) throw Revert("mint: liquidity > int128");
    const Amounts a = modify_position(owner, tick_lower, tick_upper, static_cast<i128>(liquidity), nullptr);
    balance0_ = checked_add(balance0_, a.amount0);
    balance1_ = checked_add(balance1_, a.amount1);
    return a;
}

Amounts Pool::burn(Owner owner, int tick_lower, int tick_upper, u128 liquidity) {
    if (liquidity > static_cast<u128>(~(u128(1) << 127))) throw Revert("burn: liquidity > int128");
    const Amounts a =
        modify_position(owner, tick_lower, tick_upper, -static_cast<i128>(liquidity), nullptr);
    PositionInfo& pos = positions_[{owner, tick_lower, tick_upper}];
    pos.tokens_owed0 += a.amount0;
    pos.tokens_owed1 += a.amount1;
    return a;
}

Amounts Pool::collect(Owner owner, int tick_lower, int tick_upper, const U256& max0,
                      const U256& max1) {
    auto it = positions_.find({owner, tick_lower, tick_upper});
    if (it == positions_.end()) return {};
    PositionInfo& pos = it->second;
    Amounts out;
    out.amount0 = max0 > pos.tokens_owed0 ? pos.tokens_owed0 : max0;
    out.amount1 = max1 > pos.tokens_owed1 ? pos.tokens_owed1 : max1;
    pos.tokens_owed0 -= out.amount0;
    pos.tokens_owed1 -= out.amount1;
    balance0_ = checked_sub(balance0_, out.amount0);  // throws if the pool were ever insolvent
    balance1_ = checked_sub(balance1_, out.amount1);
    if (pos.liquidity == 0 && pos.tokens_owed0.is_zero() && pos.tokens_owed1.is_zero())
        positions_.erase(it);
    return out;
}

const PositionInfo* Pool::position(Owner owner, int tick_lower, int tick_upper) const {
    auto it = positions_.find({owner, tick_lower, tick_upper});
    return it == positions_.end() ? nullptr : &it->second;
}

Amounts Pool::uncollected_fees(Owner owner, int tick_lower, int tick_upper) const {
    const PositionInfo* p = position(owner, tick_lower, tick_upper);
    if (!p) return {};
    const auto [inside0, inside1] = fee_growth_inside(tick_lower, tick_upper);
    const U256 liq = U256::from_u128(p->liquidity);
    return {p->tokens_owed0 + mul_div(inside0 - p->fee_growth_inside0_last, liq, kQ128),
            p->tokens_owed1 + mul_div(inside1 - p->fee_growth_inside1_last, liq, kQ128)};
}

Amounts Pool::position_amounts(Owner owner, int tick_lower, int tick_upper) const {
    const PositionInfo* p = position(owner, tick_lower, tick_upper);
    if (!p || p->liquidity == 0) return {};
    return get_amounts_for_liquidity(sqrt_price_, get_sqrt_ratio_at_tick(tick_lower),
                                     get_sqrt_ratio_at_tick(tick_upper), p->liquidity);
}

// ------------------------------------------------------------------- swap

SwapResult Pool::swap(const SwapParams& params) { return swap_impl<true>(params); }

SwapResult Pool::quote(const SwapParams& params) const {
    // swap_impl<false> performs no writes; the const_cast only lets both paths share code.
    return const_cast<Pool*>(this)->swap_impl<false>(params);
}

template <bool Commit>
SwapResult Pool::swap_impl(const SwapParams& params) {
    if (params.amount.magnitude.is_zero()) throw Revert("AS");
    const bool zfo = params.zero_for_one;
    const U256 limit = params.sqrt_price_limit.value_or(zfo ? kMinSqrtRatio + U256{1}
                                                            : kMaxSqrtRatio - U256{1});
    if (zfo ? !(limit < sqrt_price_ && limit > kMinSqrtRatio)
            : !(limit > sqrt_price_ && limit < kMaxSqrtRatio))
        throw Revert("SPL");

    std::uint32_t fee = cfg_.fee_pips;
    if (hooks_) {
        if (auto f = hooks_->before_swap(*this, params)) {
            if (*f >= kFeeDenominator) throw Revert("hook fee too large");
            fee = *f;
        }
    }

    SwapResult res;
    res.sqrt_price_before = sqrt_price_;
    res.tick_before = tick_;
    res.fee_pips = fee;

    const bool exact_in = params.amount.exact_in;
    AmountSpecified remaining = params.amount;
    U256 amount_calculated;  // output (exact in) or input incl. fee (exact out)
    U256 sqrt_price = sqrt_price_;
    int tick = tick_;
    u128 liquidity = liquidity_;
    U256 fee_growth_global = zfo ? fee_growth_global0_ : fee_growth_global1_;
    U256 total_fee;

    while (!remaining.magnitude.is_zero() && sqrt_price != limit) {
        const U256 step_start = sqrt_price;
        auto [tick_next, initialized] = next_initialized_tick_within_one_word(tick, zfo);
        if (tick_next < kMinTick) tick_next = kMinTick;
        if (tick_next > kMaxTick) tick_next = kMaxTick;
        const U256 sqrt_next = get_sqrt_ratio_at_tick(tick_next);
        const U256 target = (zfo ? sqrt_next < limit : sqrt_next > limit) ? limit : sqrt_next;

        const SwapStep step = compute_swap_step(sqrt_price, target, liquidity, remaining, fee);
        sqrt_price = step.sqrt_price_next;
        ++res.steps;

        if (exact_in) {
            remaining.magnitude = checked_sub(remaining.magnitude, step.amount_in + step.fee_amount);
            amount_calculated += step.amount_out;
        } else {
            remaining.magnitude = checked_sub(remaining.magnitude, step.amount_out);
            amount_calculated += step.amount_in + step.fee_amount;
        }
        total_fee += step.fee_amount;
        if (liquidity > 0)
            fee_growth_global += mul_div(step.fee_amount, kQ128, U256::from_u128(liquidity));

        if (sqrt_price == sqrt_next) {
            if (initialized) {
                auto it = ticks_.find(tick_next);
                i128 net = it->second.liquidity_net;
                if constexpr (Commit) {
                    // Tick.cross: flip fee growth outside relative to the current globals.
                    const U256 g0 = zfo ? fee_growth_global : fee_growth_global0_;
                    const U256 g1 = zfo ? fee_growth_global1_ : fee_growth_global;
                    it->second.fee_growth_outside0 = g0 - it->second.fee_growth_outside0;
                    it->second.fee_growth_outside1 = g1 - it->second.fee_growth_outside1;
                }
                if (zfo) net = -net;
                liquidity = add_delta(liquidity, net);
                ++res.ticks_crossed;
            }
            tick = zfo ? tick_next - 1 : tick_next;
        } else if (sqrt_price != step_start) {
            tick = get_tick_at_sqrt_ratio(sqrt_price);
        }
    }

    const U256 specified_used = params.amount.magnitude - remaining.magnitude;
    res.amount_in = exact_in ? specified_used : amount_calculated;
    res.amount_out = exact_in ? amount_calculated : specified_used;
    res.fee_paid = total_fee;
    res.sqrt_price_after = sqrt_price;
    res.tick_after = tick;

    if constexpr (Commit) {
        sqrt_price_ = sqrt_price;
        tick_ = tick;
        liquidity_ = liquidity;
        if (zfo) {
            fee_growth_global0_ = fee_growth_global;
            balance0_ = checked_add(balance0_, res.amount_in);
            balance1_ = checked_sub(balance1_, res.amount_out);
        } else {
            fee_growth_global1_ = fee_growth_global;
            balance1_ = checked_add(balance1_, res.amount_in);
            balance0_ = checked_sub(balance0_, res.amount_out);
        }
        if (hooks_) hooks_->after_swap(*this, params, res);
    }
    return res;
}

template SwapResult Pool::swap_impl<true>(const SwapParams&);
template SwapResult Pool::swap_impl<false>(const SwapParams&);

}  // namespace tidepool::amm
