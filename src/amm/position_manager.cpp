// SPDX-License-Identifier: MIT
#include "tidepool/amm/position_manager.hpp"

namespace tidepool::amm {

MintResult PositionManager::mint(int tick_lower, int tick_upper, const U256& amount0_desired,
                                 const U256& amount1_desired, const U256& amount0_min,
                                 const U256& amount1_min) {
    const u128 liquidity = get_liquidity_for_amounts(
        pool_.sqrt_price(), get_sqrt_ratio_at_tick(tick_lower), get_sqrt_ratio_at_tick(tick_upper),
        amount0_desired, amount1_desired);
    if (liquidity == 0) throw Revert("PM: zero liquidity");

    // Check slippage against a quote before touching the pool (the contract checks after
    // and reverts; the outcome is the same, but here a revert must leave no trace).
    const Amounts expected = get_amounts_for_liquidity(
        pool_.sqrt_price(), get_sqrt_ratio_at_tick(tick_lower), get_sqrt_ratio_at_tick(tick_upper),
        liquidity);
    if (expected.amount0 < amount0_min || expected.amount1 < amount1_min)
        throw Revert("Price slippage check");

    const std::uint64_t id = next_id_++;
    const Amounts paid = pool_.mint(id, tick_lower, tick_upper, liquidity);
    positions_[id] = {tick_lower, tick_upper, liquidity};
    return {id, liquidity, paid};
}

Amounts PositionManager::decrease_liquidity(std::uint64_t token_id, u128 liquidity,
                                            const U256& amount0_min, const U256& amount1_min) {
    auto it = positions_.find(token_id);
    if (it == positions_.end()) throw Revert("PM: invalid token id");
    ManagedPosition& p = it->second;
    if (liquidity > p.liquidity) throw Revert("PM: not enough liquidity");
    const Amounts quoted = get_amounts_for_liquidity(pool_.sqrt_price(),
                                                     get_sqrt_ratio_at_tick(p.tick_lower),
                                                     get_sqrt_ratio_at_tick(p.tick_upper), liquidity);
    if (quoted.amount0 < amount0_min || quoted.amount1 < amount1_min)
        throw Revert("Price slippage check");
    const Amounts out = pool_.burn(token_id, p.tick_lower, p.tick_upper, liquidity);
    p.liquidity -= liquidity;
    return out;
}

Amounts PositionManager::collect(std::uint64_t token_id) {
    auto it = positions_.find(token_id);
    if (it == positions_.end()) throw Revert("PM: invalid token id");
    const ManagedPosition& p = it->second;
    // A zero burn "pokes" the position so accrued fees are credited before collecting.
    if (p.liquidity > 0) pool_.burn(token_id, p.tick_lower, p.tick_upper, 0);
    return pool_.collect(token_id, p.tick_lower, p.tick_upper);
}

Amounts PositionManager::close(std::uint64_t token_id) {
    auto it = positions_.find(token_id);
    if (it == positions_.end()) throw Revert("PM: invalid token id");
    if (it->second.liquidity > 0) decrease_liquidity(token_id, it->second.liquidity);
    const Amounts out = collect(token_id);
    positions_.erase(token_id);
    return out;
}

const ManagedPosition* PositionManager::get(std::uint64_t token_id) const {
    auto it = positions_.find(token_id);
    return it == positions_.end() ? nullptr : &it->second;
}

Amounts PositionManager::uncollected_fees(std::uint64_t token_id) const {
    const ManagedPosition* p = get(token_id);
    return p ? pool_.uncollected_fees(token_id, p->tick_lower, p->tick_upper) : Amounts{};
}

Amounts PositionManager::principal(std::uint64_t token_id) const {
    const ManagedPosition* p = get(token_id);
    return p ? pool_.position_amounts(token_id, p->tick_lower, p->tick_upper) : Amounts{};
}

}  // namespace tidepool::amm
