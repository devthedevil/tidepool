// SPDX-License-Identifier: MIT
#include "tidepool/strategy/liquidity_manager.hpp"

#include <algorithm>
#include <cmath>

namespace tidepool::strategy {

using namespace amm;

namespace {
constexpr double kLnTick = 9.99950003333e-05;  // ln(1.0001)
}

LiquidityManager::LiquidityManager(Pool& pool, RangeParams p, double block_seconds,
                                   double initial_sigma_per_block, std::uint64_t id_base)
    : pool_(pool), pm_(pool, id_base), p_(p), block_seconds_(block_seconds),
      vol_(p.ewma_lambda, initial_sigma_per_block) {}

void LiquidityManager::on_price(double mid) {
    if (last_mid_ > 0) vol_.update(std::log(mid / last_mid_));
    last_mid_ = mid;
}

int LiquidityManager::half_width_ticks() const {
    if (p_.mode == RangeParams::Mode::Static) return p_.static_half_width_ticks;
    const double blocks = p_.horizon_hours * 3600.0 / block_seconds_;
    const double sigma_h = vol_.sigma() * std::sqrt(blocks);  // log-price sigma over horizon
    // Price moves by x in log terms <=> ln(1.0001) * ticks.
    const int ticks = static_cast<int>(std::lround(p_.width_sigmas * sigma_h / kLnTick));
    return std::clamp(ticks, p_.min_half_width_ticks, p_.max_half_width_ticks);
}

RangeTarget LiquidityManager::target_range(double unhedged_inventory) const {
    const int spacing = pool_.config().tick_spacing;
    const int hw = std::max(half_width_ticks(), spacing);
    const double inv = std::clamp(unhedged_inventory / p_.skew_inventory_ref, -1.0, 1.0);
    const int shift = static_cast<int>(std::lround(p_.skew_coeff * inv * hw));
    const int centre = pool_.tick() - shift;  // long token0 -> shift the range down
    RangeTarget t;
    t.lower = floor_to_spacing(centre - hw, spacing);
    t.upper = floor_to_spacing(centre + hw, spacing) + spacing;
    t.lower = std::max(t.lower, floor_to_spacing(kMinTick, spacing) + spacing);
    t.upper = std::min(t.upper, floor_to_spacing(kMaxTick, spacing));
    return t;
}

std::optional<RangeTarget> LiquidityManager::wants_rebalance(std::uint64_t block,
                                                             double unhedged_inventory) const {
    if (!has_position()) return target_range(unhedged_inventory);
    if (block - last_rebalance_block_ < static_cast<std::uint64_t>(p_.min_blocks_between))
        return std::nullopt;
    const int tick = pool_.tick();
    const int half = (current_.upper - current_.lower) / 2;
    const int centre = current_.lower + half;
    const bool out = tick < current_.lower || tick >= current_.upper;
    const bool drifted = std::abs(tick - centre) > p_.recenter_trigger * half;
    bool resize = false;
    if (p_.mode == RangeParams::Mode::VolAdaptive) {
        const double ratio = static_cast<double>(half_width_ticks()) / std::max(half, 1);
        resize = ratio > p_.regime_change_ratio || ratio < 1.0 / p_.regime_change_ratio;
    }
    if (out || drifted || resize) return target_range(unhedged_inventory);
    return std::nullopt;
}

LiquidityManager::CloseResult LiquidityManager::close() {
    CloseResult r;
    if (!has_position()) return r;
    const ManagedPosition* mp = pm_.get(token_id_);
    // Split the collected total into fees and principal: fees are what the position
    // earned; principal is what burning returns.
    r.fees = pm_.uncollected_fees(token_id_);
    r.principal = mp->liquidity > 0 ? pm_.decrease_liquidity(token_id_, mp->liquidity) : Amounts{};
    const Amounts got = pm_.collect(token_id_);
    pm_.close(token_id_);
    idle0_ += got.amount0;
    idle1_ += got.amount1;
    token_id_ = 0;
    return r;
}

std::optional<SwapParams> LiquidityManager::ratio_swap(const RangeTarget& t) const {
    // Per unit of liquidity at price P (raw, sqrt form s): x = 1/s - 1/sb, y = s - sa.
    // The token0 share of value the range wants is w = x*s^2 / (x*s^2 + y).
    const long double q96 = 79228162514264337593543950336.0L;
    const long double s = pool_.sqrt_price().to_long_double() / q96;
    const long double sa = get_sqrt_ratio_at_tick(t.lower).to_long_double() / q96;
    const long double sb = get_sqrt_ratio_at_tick(t.upper).to_long_double() / q96;
    const long double ss = std::clamp(s, sa, sb);
    const long double x = 1.0L / ss - 1.0L / sb;
    const long double y = ss - sa;
    const long double price_raw = s * s;  // token1 raw per token0 raw
    const long double w = (x * price_raw) / (x * price_raw + y);

    const long double v0 = idle0_.to_long_double() * price_raw;
    const long double v1 = idle1_.to_long_double();
    const long double total = v0 + v1;
    if (total <= 0) return std::nullopt;
    const long double excess0_value = v0 - w * total;  // token1-raw units of value
    // Ignore dust rebalances (< 1 bp of the book): not worth the price impact.
    if (std::fabs(excess0_value) < 1e-4L * total) return std::nullopt;
    if (excess0_value > 0) {
        return SwapParams{true, {U256::from_long_double(excess0_value / price_raw), true}, std::nullopt};
    }
    return SwapParams{false, {U256::from_long_double(-excess0_value), true}, std::nullopt};
}

void LiquidityManager::apply_swap(const SwapParams& p, const SwapResult& r) {
    if (p.zero_for_one) {
        idle0_ = checked_sub(idle0_, r.amount_in);
        idle1_ += r.amount_out;
    } else {
        idle1_ = checked_sub(idle1_, r.amount_in);
        idle0_ += r.amount_out;
    }
}

bool LiquidityManager::open(const RangeTarget& t, std::uint64_t block) {
    const u128 liq = get_liquidity_for_amounts(pool_.sqrt_price(), get_sqrt_ratio_at_tick(t.lower),
                                               get_sqrt_ratio_at_tick(t.upper), idle0_, idle1_);
    if (liq == 0) return false;
    const MintResult m = pm_.mint(t.lower, t.upper, idle0_, idle1_);
    idle0_ = checked_sub(idle0_, m.paid.amount0);
    idle1_ = checked_sub(idle1_, m.paid.amount1);
    token_id_ = m.token_id;
    current_ = t;
    last_rebalance_block_ = block;
    ++rebalances_;
    return true;
}

bool LiquidityManager::in_range() const {
    return has_position() && pool_.tick() >= current_.lower && pool_.tick() < current_.upper;
}

Amounts LiquidityManager::principal() const {
    return has_position() ? pm_.principal(token_id_) : Amounts{};
}
Amounts LiquidityManager::uncollected_fees() const {
    return has_position() ? pm_.uncollected_fees(token_id_) : Amounts{};
}

}  // namespace tidepool::strategy
