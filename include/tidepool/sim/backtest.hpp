// SPDX-License-Identifier: MIT
// Block-by-block event-driven backtest of an AMM pool and the agents around it.
//
// Each 12-second block:
//   1. the CEX mid moves (jump diffusion) and the gas base fee updates;
//   2. arbitrage race: a competing arbitrageur and (optionally) our arb desk both see the
//      CEX/DEX gap; the winner is random; public transactions can be sandwiched or revert;
//   3. uninformed noise traders swap against the pool (the LPs' fee income);
//   4. our LP book re-centres its range if needed (close -> ratio swap -> mint);
//   5. the hedger trades the perp to keep net token0 exposure in a band;
//   6. everything is marked to the CEX mid, P&L is attributed, risk limits are checked.
//
// All on-chain state changes go through the exact integer pool, so fees, price impact and
// rounding are those of the real contract; the stochastic parts are the market and agents.
#pragma once

#include <string>
#include <vector>

#include "tidepool/amm/hooks.hpp"
#include "tidepool/exec/gas.hpp"
#include "tidepool/exec/mev.hpp"
#include "tidepool/risk/hedger.hpp"
#include "tidepool/risk/risk_engine.hpp"
#include "tidepool/sim/market.hpp"
#include "tidepool/strategy/arbitrage.hpp"
#include "tidepool/strategy/liquidity_manager.hpp"

namespace tidepool::sim {

enum class ExecMode {
    NaivePublic,  // public mempool, fixed slippage tolerance, no pre-trade re-simulation
    MevAware      // router: pre-trade simulation, private bundles vs public by expected cost
};
const char* to_string(ExecMode m);

struct NoiseParams {
    double trades_per_block = 3.0;
    double median_usd = 5'000;
    double log_sigma = 1.2;  // lognormal size dispersion
};

struct CompetitorParams {
    bool enabled = true;
    double min_profit_usd = 2.0;
    double win_prob = 0.5;  // chance they land before us when both go for the same gap
};

struct BacktestConfig {
    std::string name = "run";
    std::uint64_t seed = 1;
    double days = 2.0;
    double block_seconds = 12.0;
    MarketParams market{};
    exec::GasParams gas{};

    // pool: an ETH/USDC-like 0.05% pool
    std::uint32_t fee_pips = 500;
    int tick_spacing = 10;
    double background_full_range_usd = 40e6;
    double background_concentrated_usd = 60e6;
    double background_range_pct = 0.10;
    bool dynamic_fee_hook = false;
    amm::VolatilityFeeHook::Params hook{};

    NoiseParams noise{};
    CompetitorParams competitor{};

    // our LP book
    bool lp_enabled = true;
    double lp_capital_usd = 2e6;
    strategy::RangeParams range{};
    risk::HedgeParams hedge{};

    // our arbitrage desk
    bool arb_enabled = false;
    strategy::ArbParams arb{};
    double arb_hedge_latency_ms = 2.5;

    // execution
    ExecMode exec_mode = ExecMode::MevAware;
    double naive_slippage_bps = 50.0;
    exec::RouterParams router{};

    risk::RiskLimits limits{};
    int series_every_blocks = 150;  // 30 minutes
};

struct LpStats {
    double capital_usd = 0;
    double fees_usd = 0;
    double lvr_usd = 0;                // adverse selection: LP vs. a rebalancing portfolio
    double rebalance_swap_cost_usd = 0;// LP fee + price impact + MEV on our own ratio swaps
    double gas_usd = 0;
    double tips_usd = 0;
    double hedge_cost_usd = 0;         // perp taker fees + spread/latency slippage
    double funding_usd = 0;
    double directional_usd = 0;        // residual: P&L from unhedged token0 exposure
    double net_pnl_usd = 0;
    int rebalances = 0;
    int child_swaps = 0;               // rebalance swaps clipped to the per-order limit
    int failed_actions = 0;            // reverts inside LP actions (should stay 0)
    int hedge_trades = 0;
    int swaps_sandwiched = 0;
    double mev_loss_usd = 0;
    double time_in_range = 0;          // fraction of blocks
    double avg_abs_unhedged_delta = 0; // token0 units
    double max_abs_unhedged_delta = 0;
    double fee_apr = 0;
    double net_apr = 0;
    double sharpe = 0;                 // annualised, from hourly P&L
    double max_drawdown_usd = 0;
    double worst_day_usd = 0;          // largest intraday drop from that day's high-water mark
};

struct ArbStats {
    int opportunities = 0, attempts = 0, filled = 0, reverted = 0, sandwiched = 0, front_run = 0;
    int lost_race = 0, not_included = 0, risk_rejected = 0, routed_private = 0;
    int losing_fills = 0;          // filled but realised P&L < 0 (raced, copied or sandwiched)
    double expected_pnl_usd = 0;   // sum of pre-trade estimates for filled trades
    double realized_pnl_usd = 0;
    double gas_usd = 0, revert_gas_usd = 0, tips_usd = 0, cex_fees_usd = 0;
    double hedge_slippage_usd = 0; // CEX leg vs. decision-time book (latency)
    double mev_loss_usd = 0;
    double volume_usd = 0;
    double fill_rate() const { return attempts ? double(filled) / attempts : 0.0; }
    double capture() const { return expected_pnl_usd > 0 ? realized_pnl_usd / expected_pnl_usd : 0.0; }
};

struct RiskSummary {
    std::uint64_t accepted = 0;
    std::uint64_t rejected[static_cast<int>(risk::Reject::Count_)] = {};
    bool killed = false;
    std::string kill_reason;
};

struct SeriesPoint {
    double hours = 0, cex_mid = 0, pool_price = 0;
    double lp_net_pnl = 0, arb_pnl = 0, unhedged_delta = 0;
    int lower = 0, upper = 0;
    bool in_range = false;
};

struct BacktestReport {
    std::string name;
    std::uint64_t seed = 0;
    std::uint64_t blocks = 0;
    double days = 0;
    double start_price = 0, end_price = 0;
    double pool_volume_usd = 0, noise_volume_usd = 0, competitor_arb_volume_usd = 0;
    LpStats lp;
    ArbStats arb;
    RiskSummary risk;
    std::vector<SeriesPoint> series;
    double wall_seconds = 0;
};

BacktestReport run_backtest(const BacktestConfig& cfg);

}  // namespace tidepool::sim
