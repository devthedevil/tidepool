// SPDX-License-Identifier: MIT
// NFT-style position manager over a Pool, mirroring the periphery
// NonfungiblePositionManager / v4 PositionManager flow: liquidity is computed from
// desired token amounts, and amount-min slippage checks revert like the contract.
#pragma once

#include <cstdint>
#include <unordered_map>

#include "tidepool/amm/pool.hpp"

namespace tidepool::amm {

struct ManagedPosition {
    int tick_lower = 0, tick_upper = 0;
    u128 liquidity = 0;
};

struct MintResult {
    std::uint64_t token_id = 0;
    u128 liquidity = 0;
    Amounts paid;
};

class PositionManager {
public:
    /// token ids are allocated from `id_base` so several managers can share one pool.
    explicit PositionManager(Pool& pool, std::uint64_t id_base = 1'000'000)
        : pool_(pool), next_id_(id_base) {}

    MintResult mint(int tick_lower, int tick_upper, const U256& amount0_desired,
                    const U256& amount1_desired, const U256& amount0_min = U256{},
                    const U256& amount1_min = U256{});
    /// Removes `liquidity` and returns the principal now owed (not yet collected).
    Amounts decrease_liquidity(std::uint64_t token_id, u128 liquidity,
                               const U256& amount0_min = U256{}, const U256& amount1_min = U256{});
    /// Collects principal and fees owed to the position.
    Amounts collect(std::uint64_t token_id);
    /// Removes all liquidity, collects everything and burns the token.
    Amounts close(std::uint64_t token_id);

    const ManagedPosition* get(std::uint64_t token_id) const;
    Amounts uncollected_fees(std::uint64_t token_id) const;
    Amounts principal(std::uint64_t token_id) const;
    Pool& pool() { return pool_; }
    const Pool& pool() const { return pool_; }

private:
    Pool& pool_;
    std::uint64_t next_id_;
    std::unordered_map<std::uint64_t, ManagedPosition> positions_;
};

}  // namespace tidepool::amm
