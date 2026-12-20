// SPDX-License-Identifier: MIT
// MEV-aware execution.
//
//  * max_sandwich(): the worst case a searcher can do to a public swap with a given
//    amountOutMin. The attacker front-runs in the same direction as far as possible while
//    the victim still clears its minimum (any further and the victim reverts and the
//    attacker earns nothing), then back-runs. Computed exactly on copies of the pool.
//  * ExecutionRouter: picks public mempool vs. private bundle and the slippage tolerance
//    by expected cost: revert risk (price drift before inclusion, lost races) and sandwich
//    loss on the public side; builder tip and missed inclusion on the private side.
//    Private bundles are revert-protected (a failing bundle is simply not included).
#pragma once

#include <vector>

#include "tidepool/amm/pool.hpp"

namespace tidepool::exec {

struct SandwichResult {
    bool profitable = false;     // attacker clears its own gas + threshold
    U256 front_run_in;           // attacker's front-run size (victim's input token, raw)
    double attacker_profit_usd = 0.0;  // before attacker gas
    double victim_loss_usd = 0.0;      // victim output lost vs. an unattacked fill
    U256 victim_out_attacked;
};

/// `in_token_usd` / `out_token_usd`: USD value of one *raw* unit of the victim's input/output token.
SandwichResult max_sandwich(const amm::Pool& pool, const amm::SwapParams& victim,
                            const U256& victim_min_out, double in_token_usd, double out_token_usd,
                            double attacker_gas_usd, double attacker_min_profit_usd = 1.0);

enum class Route { PublicMempool, PrivateBundle };
const char* to_string(Route r);

struct RouterParams {
    double p_sandwich_if_profitable = 0.85;  // searchers watching the public mempool
    double p_frontrun_copy = 0.35;           // generalised front-runners copying public arbs
    double searcher_min_profit_usd = 2.0;
    double private_tip_fraction = 0.10;      // share of expected profit bid to the builder
    double private_min_tip_usd = 1.0;
    double private_miss_prob = 0.08;         // bundle not landed in the target block
    double block_vol_bps = 4.0;              // 1-sigma price move per block
    std::vector<double> tolerances_bps{10, 30, 100};
};

struct RouteDecision {
    Route route = Route::PrivateBundle;
    double slippage_bps = 0.0;
    U256 min_out;
    double expected_cost_public = 0.0;
    double expected_cost_private = 0.0;
    double tip_usd = 0.0;
    SandwichResult sandwich;  // at the chosen public tolerance
};

class ExecutionRouter {
public:
    explicit ExecutionRouter(RouterParams p = {}) : p_(p) {}

    /// `value_usd`: expected profit (arbitrage) or value at stake (rebalance) of the swap.
    /// `p_race`: probability a competitor's transaction lands first in the same block.
    /// `race_move_bps`: how far such a competitor moves our output price (an arbitrage that
    ///   loses the race meets an already-corrected pool). A public order whose tolerance is
    ///   wider than this does not revert: it fills at a loss.
    /// `copyable`: public arbitrage can also be copied by generalised front-runners.
    RouteDecision decide(const amm::Pool& pool, const amm::SwapParams& swap, const U256& quoted_out,
                         double in_token_usd, double out_token_usd, double value_usd,
                         double gas_usd, double revert_gas_usd, double p_race,
                         double race_move_bps = 0.0, bool copyable = false) const;
    const RouterParams& params() const { return p_; }

private:
    RouterParams p_;
};

/// P(adverse move > tol) for a normally distributed per-block move.
double prob_adverse_move(double tol_bps, double sigma_bps);

}  // namespace tidepool::exec
