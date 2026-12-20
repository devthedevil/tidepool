# tidepool

[![ci](https://github.com/devthedevil/tidepool/actions/workflows/ci.yml/badge.svg)](https://github.com/devthedevil/tidepool/actions/workflows/ci.yml)

**A C++20 engine for concentrated-liquidity market making, CEX/DEX arbitrage and MEV-aware execution on Uniswap v3/v4-style AMMs.**

tidepool combines four things that a DeFi trading desk runs together:

1. **Exact AMM core.** A bit-exact port of the Uniswap v3 math (`TickMath`, `SqrtPriceMath`, `SwapMath`, `LiquidityAmounts`) on a 256-bit integer type with 512-bit `mulDiv`, and a pool simulator (ticks, positions, fee growth, tick crossing) that moves the same number of wei as the contract. v4 uses the same math, and the pool exposes v4-style hooks.
2. **Strategies.** A liquidity manager with volatility-scaled ranges, hysteresis and inventory skew. A CEX/DEX arbitrageur that sizes trades on exact pool quotes against an L2 order book. A perpetual-swap delta hedger.
3. **Execution and risk.** Exact worst-case sandwich computation, a router that chooses between the public mempool and a private bundle (and the slippage tolerance) by expected cost, pre-trade risk checks, and a latching reduce-only kill switch.
4. **Research harness.** A deterministic block-by-block backtester with P&L attribution (fees, LVR, swap costs, gas, hedge costs, funding, directional), TCA for every arbitrage, microbenchmarks, and a multi-threaded event-driven runtime with lock-free queues and latency histograms.

> All market data here is **synthetic** (a jump-diffusion CEX price, simulated order flow, competing arbitrageurs and searchers). The on-chain mechanics are exact; the market around them is a model. The results below are what that model produces, and the scenarios exist to compare policies under identical conditions, not to forecast returns.

---

## Results

`tidepool_backtest --days 5 --seeds 10` runs each scenario on the same 10 random market paths, each 5 days of 12-second blocks. Values are mean ± standard deviation across seeds, in USD per 5 days, for a $2M LP book in a $100M ETH/USDC 0.05% pool. Full output: [`docs/backtest_results.md`](docs/backtest_results.md).

### MEV-aware execution vs. sending to the public mempool

The arbitrage desk competes with another arbitrageur, generalized front-runners that copy profitable public transactions, and sandwich searchers.

| execution | attempts | losing fills | reverted | front-run | arb P&L | captured vs. pre-trade estimate |
|---|---|---|---|---|---|---|
| public, 50 bps slippage | 2781 | 1660 | 6 | 1052 | −$1.2k ± 27.1k | 1% |
| public, 5 bps slippage | 2865 | 1308 | 382 | 1009 | $25.9k ± 13.8k | 32% |
| **MEV-aware router** | 3668 | **0** | **0** | **0** | **$58.7k ± 24.8k** | **90%** |

A public arbitrage that loses the race doesn't fail cleanly. With a loose `amountOutMin` it fills against a pool the competitor has already corrected, so it loses money. With a tight one it reverts and still burns gas. The router pre-simulates each order and sends contested ones as revert-protected private bundles: a lost race costs nothing, and the 10% builder tip is the price of that certainty.

### Delta hedging an LP book

| book | net P&L | fees | LVR | hedge cost | avg \|delta\| | worst day | breached $50k daily limit |
|---|---|---|---|---|---|---|---|
| static ±4%, unhedged | $17k ± 157k | $48.8k | −$77.7k | – | 332 ETH | −$84.5k | 7 / 10 seeds |
| vol-adaptive, unhedged | $15k ± 141k | $43.8k | −$68.8k | – | 340 ETH | −$82.9k | 7 / 10 |
| vol-adaptive + inventory skew | −$5k ± 162k | $41.5k | −$70.9k | – | 284 ETH | −$81.6k | 4 / 10 |
| **vol-adaptive + perp hedge** | −$41k ± **40k** | $39.1k | −$60.9k | −$10.6k | **0.5 ETH** | **−$32.3k** | **1 / 10** |

Hedging takes the book from roughly 330 ETH of directional exposure to 0.5 ETH, cuts the spread of outcomes across seeds by 4×, and cuts daily-limit breaches from 7 in 10 to 1 in 10. It also shows the economics underneath: **once the directional P&L is removed, what remains is fees minus LVR**, and at this pool's baseline flow LVR is larger.

### When does providing liquidity pay? (hedged book)

| uninformed flow | fees | LVR | net P&L |
|---|---|---|---|
| 0.5× (1.5 swaps/block) | $25.9k | −$45.3k | −$30.1k ± 16.9k |
| 1× (3 swaps/block) | $39.1k | −$60.9k | −$41.1k ± 40.1k |
| 2× (6 swaps/block) | $73.2k | −$47.0k | **+$5.5k ± 30.1k** |
| 4× (12 swaps/block) | $169.2k | −$52.7k | **+$78.5k ± 75.0k** |

LVR is set by volatility and liquidity, and barely changes with flow. Fees scale with uninformed volume. The hedged book breaks even at about 2× this pool's baseline flow, which is the right question to ask of any pool before deploying capital into it.

### Hedge band: trading cost against residual risk

| band | hedge cost | avg \|delta\| | std. dev. of directional P&L |
|---|---|---|---|
| 0.5 ETH | −$13.1k | 0.1 ETH | $243 |
| 1.5 ETH | −$10.6k | 0.5 ETH | $324 |
| 4 ETH | −$8.5k | 1.4 ETH | $456 |
| 10 ETH | −$7.0k | 3.7 ETH | $1,449 |
| 25 ETH | −$5.4k | 9.0 ETH | $2,790 |

### Findings that came out negative, reported as measured

- **Volatility-scaled ranges did not beat a well-chosen static range here.** Their fees and LVR are similar, and the extra re-centring costs more in swaps (−$10.5k vs. −$0.3k). They do adapt to vol regimes, which this 5-day window rarely tests. Before the volatility estimator's half-life was lengthened from 28 minutes to 2.3 hours, the adaptive policy re-centred 3× as often, purely on estimator noise.
- **Inventory skew** lowers average inventory by 17% and daily-limit breaches from 7/10 to 4/10 on an unhedged book. Leaning every rebalance against inventory costs more in swaps, though, so its net P&L is lower. On a hedged book there's no inventory to skew against.
- **The volatility-scaled dynamic fee hook** (v4) made no significant difference in this model (−$43.8k vs. −$41.1k, well within noise). Arbitrage flow pays the higher fee, but so does the uninformed flow, and the fee reacts after volatility has already shown up.

---

## Architecture

```mermaid
flowchart LR
  subgraph feed[Market data]
    CEX[CEX L2 book<br/>jump diffusion]
    CHAIN[Blocks, swaps,<br/>gas base fee]
  end
  subgraph core[Exact AMM core]
    MATH[U256 / mulDiv<br/>TickMath, SqrtPriceMath, SwapMath]
    POOL[Pool: ticks, positions,<br/>fee growth, hooks]
    PM[PositionManager]
    MATH --> POOL --> PM
  end
  subgraph strat[Strategies]
    LM[LiquidityManager<br/>vol-scaled range, skew]
    ARB[Arbitrageur<br/>exact quote x book walk]
    HEDGE[PerpHedger<br/>band, clipping, funding]
  end
  subgraph exec[Execution]
    ROUTER[ExecutionRouter<br/>public vs private, tolerance]
    SAND[max_sandwich<br/>exact worst case]
  end
  RISK[RiskEngine<br/>pre-trade checks,<br/>reduce-only kill switch]
  CEX --> ARB & HEDGE & LM
  CHAIN --> POOL
  POOL --> ARB & LM
  PM --> LM
  ARB --> RISK
  LM --> RISK
  HEDGE --> RISK
  RISK --> ROUTER
  SAND --> ROUTER
  ROUTER --> POOL
```

| layer | files | what it does |
|---|---|---|
| integer core | `core/u256.hpp`, `src/amm/u256.cpp` | 256-bit unsigned type with EVM wrapping semantics; `mul_div`/`mul_div_up` over a 512-bit product (Knuth algorithm D on 64-bit limbs) |
| AMM math | `amm/math.hpp` | line-by-line port of the v3 libraries, including every rounding direction and revert |
| pool | `amm/pool.hpp` | mint / burn / collect / swap / quote; fee growth inside/outside; tick crossing that reproduces `nextInitializedTickWithinOneWord` word boundaries, so the step sequence (and every rounding) matches the contract; failed calls leave no partial state |
| v4 surface | `amm/hooks.hpp`, `amm/position_manager.hpp` | `before_swap`/`after_swap` hooks with dynamic-fee override; NFT-style positions with `amountMin` slippage checks |
| arbitrage | `strategy/arbitrage.hpp` | no-arbitrage band test, size bound from a price-limited exact quote, cheap profitability pre-filter, golden-section search over exact quotes and a full book walk |
| LP management | `strategy/liquidity_manager.hpp` | EWMA volatility, range width = k·σ·√horizon, re-centre trigger plus minimum interval, regime resize, inventory skew, exact ratio-swap sizing, liquidity from token amounts |
| MEV | `exec/mev.hpp` | exact optimal sandwich subject to the victim not reverting; router cost model with sandwich loss, price drift, races, generalized front-runners, builder tip, missed inclusion |
| risk | `risk/risk_engine.hpp`, `risk/hedger.hpp` | per-order notional, delta, price band, gas cap, per-block rate limit; daily-loss and drawdown kill switch (latching, reduce-only); band hedger that splits large hedges into child orders under the per-order limit |
| simulation | `sim/` | jump-diffusion CEX plus L2 book, EIP-1559-style gas, background LPs, noise traders, competing arbitrageur, searchers, deterministic RNG (identical across compilers) |
| runtime | `util/spsc_queue.hpp`, `util/latency.hpp`, `apps/live_engine.cpp` | cache-line-separated lock-free SPSC ring; log-linear latency histogram; feed → strategy → gateway threads |

## Correctness

- **Golden vectors.** `tools/uniswap_ref.py` is an independent arbitrary-precision Python port of the same libraries. It generates 13,105 vectors (`mul_div`, `TickMath` both directions, amount deltas, `computeSwapStep` exact in and out across fee tiers), and the C++ matches all of them **bit for bit**.
- **Published Uniswap case.** The C++ reproduces `SwapMath.spec`'s "exact amount in that gets capped at price target" case exactly: `amountIn = 9975124224178055`, `feeAmount = 5988667735148`, `amountOut = 9925619580021728`.
- **Constants.** The script checks each `TickMath` constant against a 100-digit decimal evaluation of `sqrt(1.0001)^tick`.
- **Invariants.** A 4,000-operation fuzz test of random mints, burns, swaps and collects checks that the pool never pays out more than it holds, that active liquidity always equals the sum of in-range positions, and that only rounding dust remains when everyone exits. Further tests: a round trip never profits; `quote` is pure and equals `swap`; fees split exactly pro rata; tick-bitmap word semantics.
- **Strategy and risk tests.** Arbitrage sizing is a local optimum and the trade narrows the gap without overshooting the fee band; a sandwich never makes the victim revert and is bounded by its tolerance; the kill switch latches and allows only reduce-only orders; the hedger respects its band and order clipping; large one-sided rebalances are split into child orders; backtests are bit-for-bit deterministic.
- **Builds.** 36 tests pass under GCC 13 and Clang 18 (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion`, zero warnings) and under AddressSanitizer + UndefinedBehaviorSanitizer. CI runs all three.

## Performance

Single core of a 2-vCPU cloud VM (Intel Xeon), GCC 13 `-O3`. Full output: [`docs/bench_results.txt`](docs/bench_results.txt).

| operation | time |
|---|---|
| `mul_div`, 512-bit intermediate | 55 ns |
| `get_sqrt_ratio_at_tick` / `get_tick_at_sqrt_ratio` | 116 ns / 281 ns |
| `compute_swap_step` | 355 ns |
| pool quote, $10k, no tick crossed | 0.72 µs |
| pool quote, $5M, crossing 8 initialized ticks | 3.8 µs |
| arbitrage check inside the no-arb band | 0.24 µs |
| full arbitrage sizing (≈30 exact quotes + book walks) | 48 µs |
| exact worst-case sandwich, $750k victim | 121 µs |
| SPSC push + pop | 2.4 ns |
| backtest (LP + arb desk + MEV routing) | ~11,000 blocks/s ≈ 1.5 days of chain per second |

**Live engine** (`tidepool_live_engine --rate 20000`): the strategy thread spends a median **0.30 µs** per event (p99 42 µs, the tail being band crosses that need sizing). End-to-end queueing tails on this VM are dominated by three busy-polling threads sharing two vCPUs. Run it with `--pin` on four or more cores for representative numbers.

## Build and run

Requires CMake ≥ 3.20 and GCC ≥ 12 or Clang ≥ 16 (uses `unsigned __int128`). No third-party dependencies.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/tidepool_tests                                 # 36 tests, < 1 s
./build/tidepool_backtest --days 5 --seeds 10          # all suites (~2 min on 2 cores)
./build/tidepool_backtest --suite exec --csv run.csv   # one suite + time series
./build/tidepool_arb_scan --gap-bps 20                 # one dislocation, every number shown
./build/tidepool_live_engine --events 200000 --rate 20000 --pin
./build/tidepool_bench

# sanitizers
cmake -S . -B build-asan -DTIDEPOOL_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan -j

# regenerate golden vectors (Python 3 standard library only)
python3 tools/uniswap_ref.py --out tests/data --seed 7
```

Example of `tidepool_arb_scan --gap-bps 20` (abridged; full output in [`docs/arb_scan_example.txt`](docs/arb_scan_example.txt)):

```
arbitrage: BUY 72.1921 ETH on the DEX, sell on the CEX
  DEX leg             216755.27 USDC   (exact pool quote, LP fee included)
  CEX leg             216926.29 USDC   (book walk)
  gross                  171.03
  CEX taker fee          -43.39
  gas                     -4.88
  net                    122.76 USDC   (5.66 bps of notional)
routing: expected cost public $170.61 (best tolerance 10 bps) vs private $74.18 (tip $12.28) -> private
```

## Project layout

```
include/tidepool/
  core/      u256.hpp, units.hpp
  amm/       math.hpp, pool.hpp, position_manager.hpp, hooks.hpp
  strategy/  arbitrage.hpp, liquidity_manager.hpp
  exec/      mev.hpp, gas.hpp
  risk/      risk_engine.hpp, hedger.hpp
  sim/       market.hpp, rng.hpp, backtest.hpp
  util/      spsc_queue.hpp, latency.hpp
src/         implementations
apps/        backtest.cpp, arb_scan.cpp, live_engine.cpp
bench/       bench_main.cpp
tests/       test_math.cpp, test_pool.cpp, test_strategy.cpp, data/ (golden vectors)
tools/       uniswap_ref.py (independent reference + vector generator)
docs/        backtest_results.md, bench_results.txt, live_engine_results.txt, sample_series.csv
```

## Model and limitations

The pool is exact; everything else is a model, and these choices drive the results:

- **CEX price:** geometric Brownian motion (65% annualized vol) plus Poisson jumps (2 a day, σ = 1.2%). L2 book: ±0.5 bp touch, 10 levels of growing size. No CEX order-book impact persists between trades.
- **Flow:** uninformed traders send Poisson arrivals with log-normal sizes (median $5k) in random directions. Informed flow comes from a competing arbitrageur that wins a race against our desk 50% of the time; public arbitrage transactions are copied with probability 0.35; sandwiches happen when they're profitable after gas.
- **Private bundles** land in the target block 92% of the time and are revert-protected; the builder tip is 10% of expected profit.
- **Hedging** uses a linear perp at the CEX price with a 2 bp taker fee, 3 ms of latency drift and 8% annualized funding. Margin and liquidation aren't modeled.
- **Not modeled:** multi-block MEV, L2 sequencer ordering, oracle and TWAP effects, protocol fees, the fee-on-transfer and rebasing token cases, and cross-pool routing.
- **LVR** is measured block by block as the gap between the LP position and a portfolio that holds the same token0 quantity, rebalanced every block at the CEX price (Milionis et al., 2022). It includes the gamma effect of uninformed trades.

## Roadmap

- Replay real data: Uniswap `Swap`/`Mint`/`Burn` logs and CEX trades, through the same pool and the same strategies.
- Differential tests against the Solidity contracts on a forked EVM (Foundry), using the existing vector format.
- Real v4 `PoolManager` singleton semantics (flash accounting, deltas) and hook permissions.
- Several pools per engine, with sharded strategy threads behind the SPSC fabric.

## License

MIT
