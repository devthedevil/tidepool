tidepool backtest: 10 seeds x 5.0 days per scenario (synthetic market; see README)

## LP range management and hedging

- **static-unhedged**: fixed ±4% range, re-centre only when out of range, no hedge
- **adaptive-unhedged**: vol-scaled width (2.5σ over 8h), early re-centre, no hedge
- **adaptive-unhedged-skew**: as above + inventory skew: ranges lean against held inventory
- **adaptive-hedged**: vol-scaled width + perp delta hedge (±1.5 ETH band)

| scenario | net P&L | fees | LVR | rebalance swaps | gas+tips | hedge cost | funding | directional | rebalances | in range | avg abs delta (ETH) | worst day | max DD |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| static-unhedged | 17125 ± 157115 | 48790 ± 24897 | -77705 ± 77840 | -341 ± 7988 | -152 ± 172 | 0 ± 0 | 0 ± 0 | 46532 ± 104169 | 5 ± 3 | 100% ± 0% | 332.1 ± 152.9 | -84469 ± 78181 | 120512 ± 141120 |
| adaptive-unhedged | 15280 ± 141124 | 43844 ± 20520 | -68796 ± 58364 | -10532 ± 15992 | -156 ± 118 | 0 ± 0 | 0 ± 0 | 50919 ± 98438 | 5 ± 2 | 100% ± 0% | 340.3 ± 108.1 | -82876 ± 64001 | 121058 ± 121534 |
| adaptive-unhedged-skew | -5317 ± 162427 | 41499 ± 21131 | -70892 ± 78586 | -16994 ± 26369 | -218 ± 182 | 0 ± 0 | 0 ± 0 | 41289 ± 86243 | 7 ± 3 | 100% ± 0% | 284.2 ± 93.0 | -81565 ± 91838 | 115337 ± 145616 |
| adaptive-hedged | -41087 ± 40128 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -10645 ± 3430 | 1122 ± 335 | -12 ± 324 | 5 ± 2 | 99% ± 4% | 0.5 ± 0.0 | -32341 ± 43374 | 43489 ± 40533 |

Market context (mean over seeds): pool volume $335.7M/day, of which arbitrage $113.6M/day; start 3000 -> end 3119 ± 234; 1.02s per run
seeds whose worst day exceeded the default $50k daily loss limit: static-unhedged 7/10; adaptive-unhedged 7/10; adaptive-unhedged-skew 4/10; adaptive-hedged 1/10
note: kill switch tripped in adaptive-hedged seed 1009 (daily loss limit)

## Execution: naive vs. MEV-aware (arb desk + LP book)

- **public-50bp**: public mempool, 50 bps slippage tolerance
- **public-5bp**: public mempool, 5 bps slippage tolerance
- **mev-aware**: pre-trade simulation; private bundle vs. public chosen per order by expected cost

| scenario | arb attempts | filled | losing fills | reverted | front-run / sandwiched | lost race / not incl. | arb P&L | capture vs. estimate | gas + tips | LP swaps sandwiched |
|---|---|---|---|---|---|---|---|---|---|---|
| public-50bp | 2781 ± 1028 | 2775 ± 1027 | 1660 ± 626 | 6 ± 14 | 1052 ± 420 | 0 ± 0 | -1200 ± 27070 | 1% ± 25% | 14571 ± 5489 | 0.2 ± 0.4 |
| public-5bp | 2865 ± 1144 | 2483 ± 971 | 1308 ± 527 | 382 ± 286 | 1009 ± 411 | 0 ± 0 | 25868 ± 13820 | 32% ± 7% | 13547 ± 5431 | 0.2 ± 0.4 |
| mev-aware | 3668 ± 1367 | 1695 ± 634 | 0 ± 0 | 0 ± 0 | 0 ± 0 | 1974 ± 734 | 58673 ± 24829 | 90% ± 0% | 15287 ± 5934 | 0.0 ± 0.0 |

Market context (mean over seeds): pool volume $355.6M/day, of which arbitrage $119.0M/day; start 3000 -> end 3119 ± 234; 2.15s per run
note: kill switch tripped in public-50bp seed 1004 (daily loss limit)
note: kill switch tripped in public-50bp seed 1009 (daily loss limit)

## Hedge band: cost vs. residual risk

- **band-0.5-ETH**: adaptive range, perp hedge re-trades when |delta| > 0.5 ETH
- **band-1.5-ETH**: adaptive range, perp hedge re-trades when |delta| > 1.5 ETH
- **band-4.0-ETH**: adaptive range, perp hedge re-trades when |delta| > 4.0 ETH
- **band-10.0-ETH**: adaptive range, perp hedge re-trades when |delta| > 10.0 ETH
- **band-25.0-ETH**: adaptive range, perp hedge re-trades when |delta| > 25.0 ETH

| scenario | net P&L | fees | LVR | rebalance swaps | gas+tips | hedge cost | funding | directional | rebalances | in range | avg abs delta (ETH) | worst day | max DD |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| band-0.5-ETH | -43364 ± 39946 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -13073 ± 3651 | 1121 ± 335 | 140 ± 243 | 5 ± 2 | 99% ± 4% | 0.1 ± 0.0 | -32655 ± 43307 | 45412 ± 39824 |
| band-1.5-ETH | -41087 ± 40128 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -10645 ± 3430 | 1122 ± 335 | -12 ± 324 | 5 ± 2 | 99% ± 4% | 0.5 ± 0.0 | -32341 ± 43374 | 43489 ± 40533 |
| band-4.0-ETH | -38866 ± 40288 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -8456 ± 2957 | 1122 ± 335 | 19 ± 456 | 5 ± 2 | 99% ± 4% | 1.4 ± 0.1 | -32050 ± 43307 | 41721 ± 41049 |
| band-10.0-ETH | -37686 ± 40715 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -7010 ± 2397 | 1123 ± 335 | -247 ± 1449 | 5 ± 2 | 99% ± 4% | 3.7 ± 0.2 | -31931 ± 42883 | 40827 ± 41150 |
| band-25.0-ETH | -35337 ± 40636 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -5400 ± 1769 | 1124 ± 335 | 490 ± 2790 | 5 ± 2 | 99% ± 4% | 9.0 ± 0.5 | -31939 ± 42240 | 40153 ± 41145 |

Market context (mean over seeds): pool volume $335.7M/day, of which arbitrage $113.7M/day; start 3000 -> end 3119 ± 234; 1.02s per run
seeds whose worst day exceeded the default $50k daily loss limit: band-0.5-ETH 1/10; band-1.5-ETH 1/10; band-4.0-ETH 1/10; band-10.0-ETH 1/10; band-25.0-ETH 1/10
note: kill switch tripped in band-0.5-ETH seed 1009 (daily loss limit)
note: kill switch tripped in band-1.5-ETH seed 1009 (daily loss limit)
note: kill switch tripped in band-4.0-ETH seed 1009 (daily loss limit)
note: kill switch tripped in band-10.0-ETH seed 1009 (daily loss limit)
note: kill switch tripped in band-25.0-ETH seed 1009 (daily loss limit)

## Uninformed flow: when do fees beat LVR?

- **noise-x0.5**: adaptive + hedged LP, 1.5 uninformed swaps per block (median $5k)
- **noise-x1.0**: adaptive + hedged LP, 3.0 uninformed swaps per block (median $5k)
- **noise-x2.0**: adaptive + hedged LP, 6.0 uninformed swaps per block (median $5k)
- **noise-x4.0**: adaptive + hedged LP, 12.0 uninformed swaps per block (median $5k)

| scenario | net P&L | fees | LVR | rebalance swaps | gas+tips | hedge cost | funding | directional | rebalances | in range | avg abs delta (ETH) | worst day | max DD |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| noise-x0.5 | -30121 ± 16853 | 25933 ± 5349 | -45266 ± 10586 | -3057 ± 12702 | -133 ± 63 | -8841 ± 2449 | 1139 ± 276 | 104 ± 326 | 5 ± 2 | 100% ± 0% | 0.5 ± 0.0 | -14478 ± 11734 | 32330 ± 16984 |
| noise-x1.0 | -41087 ± 40128 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -10645 ± 3430 | 1122 ± 335 | -12 ± 324 | 5 ± 2 | 99% ± 4% | 0.5 ± 0.0 | -32341 ± 43374 | 43489 ± 40533 |
| noise-x2.0 | 5457 ± 30073 | 73223 ± 39301 | -47038 ± 8951 | -4423 ± 11357 | -165 ± 71 | -17314 ± 14988 | 1075 ± 282 | 98 ± 272 | 5 ± 1 | 100% ± 0% | 0.5 ± 0.0 | -13156 ± 11276 | 14330 ± 14062 |
| noise-x4.0 | 78515 ± 75014 | 169173 ± 108553 | -52668 ± 14153 | -3462 ± 7127 | -170 ± 60 | -35521 ± 33742 | 1079 ± 290 | 85 ± 317 | 6 ± 1 | 100% ± 0% | 0.5 ± 0.0 | -11172 ± 6824 | 11332 ± 6919 |

Market context (mean over seeds): pool volume $220.4M/day, of which arbitrage $109.2M/day; start 3000 -> end 3119 ± 234; 0.97s per run
seeds whose worst day exceeded the default $50k daily loss limit: noise-x0.5 0/10; noise-x1.0 1/10; noise-x2.0 0/10; noise-x4.0 0/10
note: kill switch tripped in noise-x1.0 seed 1009 (daily loss limit)

## v4 hook: static vs. volatility-scaled LP fee

- **static-fee-5bp**: pool fee fixed at 0.05%
- **dynamic-fee-hook**: v4-style hook: fee = 5 bp x (1 + realised vol / ref), capped at 1%

| scenario | net P&L | fees | LVR | rebalance swaps | gas+tips | hedge cost | funding | directional | rebalances | in range | avg abs delta (ETH) | worst day | max DD |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| static-fee-5bp | -41087 ± 40128 | 39059 ± 9313 | -60851 ± 34755 | -9618 ± 14480 | -142 ± 84 | -10645 ± 3430 | 1122 ± 335 | -12 ± 324 | 5 ± 2 | 99% ± 4% | 0.5 ± 0.0 | -32341 ± 43374 | 43489 ± 40533 |
| dynamic-fee-hook | -43842 ± 53830 | 39588 ± 7697 | -63762 ± 43939 | -11062 ± 16718 | -121 ± 54 | -9616 ± 2272 | 1122 ± 338 | 9 ± 301 | 5 ± 2 | 99% ± 4% | 0.5 ± 0.0 | -36767 ± 57033 | 46252 ± 54519 |

Market context (mean over seeds): pool volume $335.7M/day, of which arbitrage $113.7M/day; start 3000 -> end 3119 ± 234; 1.00s per run
seeds whose worst day exceeded the default $50k daily loss limit: static-fee-5bp 1/10; dynamic-fee-hook 1/10
note: kill switch tripped in static-fee-5bp seed 1009 (daily loss limit)
note: kill switch tripped in dynamic-fee-hook seed 1009 (daily loss limit)
