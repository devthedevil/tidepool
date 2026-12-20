// SPDX-License-Identifier: MIT
// tidepool_arb_scan: price one CEX/DEX dislocation end to end and show every number.
//
//   tidepool_arb_scan [--gap-bps 15] [--price 3000] [--tvl-musd 100] [--fee-pips 500] [--gas-gwei 12]
//
// Builds a pool, moves the CEX away from it by --gap-bps, sizes the arbitrage, shows the
// sandwich exposure of the trade at several slippage tolerances, and the routing decision.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "tidepool/core/units.hpp"
#include "tidepool/exec/gas.hpp"
#include "tidepool/exec/mev.hpp"
#include "tidepool/strategy/arbitrage.hpp"

using namespace tidepool;
using namespace tidepool::amm;

int main(int argc, char** argv) {
    double gap_bps = 15, price = 3000, tvl_musd = 100, gas_gwei = 12;
    std::uint32_t fee = 500;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        const double v = std::stod(argv[i + 1]);
        if (k == "--gap-bps") gap_bps = v;
        else if (k == "--price") price = v;
        else if (k == "--tvl-musd") tvl_musd = v;
        else if (k == "--fee-pips") fee = static_cast<std::uint32_t>(v);
        else if (k == "--gas-gwei") gas_gwei = v;
    }

    Pool pool({fee, 10, 18, 6}, sqrt_price_x96_from_price(price, 18, 6));
    const double tvl = tvl_musd * 1e6;
    auto mint = [&](std::uint64_t owner, int lo, int hi, double usd) {
        const u128 L = get_liquidity_for_amounts(pool.sqrt_price(), get_sqrt_ratio_at_tick(lo),
                                                 get_sqrt_ratio_at_tick(hi), to_raw(usd / 2 / price, 18),
                                                 to_raw(usd / 2, 6));
        pool.mint(owner, lo, hi, L);
    };
    mint(1, -887270, 887270, 0.4 * tvl);
    mint(2, floor_to_spacing(pool.tick() - 953, 10), floor_to_spacing(pool.tick() + 953, 10), 0.6 * tvl);

    sim::MarketParams mp;
    mp.initial_price = price * (1.0 + gap_bps * 1e-4);
    const sim::CexMarket mkt(mp, 1);
    const sim::CexBook book = mkt.book();
    exec::GasModel gas({gas_gwei, 0, 0, 0.5, 1.0});
    const double gas_usd = gas.cost_quote(gas.usage().swap, book.mid());

    std::printf("pool: %.0f USDC/ETH, fee %.2f%%, TVL $%.0fM, active liquidity %.3e\n",
                static_cast<double>(pool.price()), fee / 1e4, tvl_musd, static_cast<double>(pool.liquidity()));
    std::printf("cex:  bid %.2f / ask %.2f  (mispricing %.1f bps)\n", book.best_bid(), book.best_ask(),
                strategy::Arbitrageur::mispricing_bps(pool, book.mid()));
    std::printf("gas:  %.1f gwei -> $%.2f per swap\n\n", gas.gas_price_gwei(), gas_usd);

    const strategy::Arbitrageur arb;
    const auto q = arb.find(pool, book, gas_usd);
    if (!q) {
        std::printf("no profitable arbitrage: inside the no-arbitrage band (LP fee + CEX fee + gas)\n");
        return 0;
    }
    std::printf("arbitrage: %s %.4f ETH on the DEX, %s on the CEX\n", q->zero_for_one ? "SELL" : "BUY",
                q->base_qty, q->zero_for_one ? "buy back" : "sell");
    std::printf("  DEX leg        %14.2f USDC   (exact pool quote, LP fee included)\n", q->dex_quote_usd);
    std::printf("  CEX leg        %14.2f USDC   (book walk)\n", q->cex_quote_usd);
    std::printf("  gross          %14.2f\n  CEX taker fee  %14.2f\n  gas            %14.2f\n", q->gross_usd,
                -q->cex_fee_usd, -q->gas_usd);
    std::printf("  net            %14.2f USDC   (%.2f bps of notional)\n", q->net_usd, q->edge_bps);
    std::printf("  pool after     %14.2f USDC/ETH\n\n",
                static_cast<double>(price_from_sqrt_price_x96(q->sqrt_price_after, 18, 6)));

    const SwapParams sp{q->zero_for_one, {q->amount_in, true}, std::nullopt};
    const double in_usd = q->zero_for_one ? book.mid() / 1e18 : 1e-6;
    const double out_usd = q->zero_for_one ? 1e-6 : book.mid() / 1e18;
    std::printf("public-mempool exposure (worst-case sandwich at each amountOutMin):\n");
    std::printf("  %-10s %-12s %-16s %-16s\n", "tolerance", "profitable", "attacker profit", "our loss");
    for (double tol : {5.0, 10.0, 30.0, 50.0, 100.0}) {
        const U256 min_out = U256::from_long_double(q->amount_out.to_long_double() * (1.0L - tol * 1e-4L));
        const auto s = exec::max_sandwich(pool, sp, min_out, in_usd, out_usd, gas_usd);
        std::printf("  %5.0f bps  %-12s %14.2f   %14.2f\n", tol, s.profitable ? "yes" : "no",
                    s.attacker_profit_usd, s.victim_loss_usd);
    }

    const exec::ExecutionRouter router;
    const double race_bps = q->gross_usd / q->dex_quote_usd * 1e4;
    const auto d = router.decide(pool, sp, q->amount_out, in_usd, out_usd, q->net_usd, gas_usd,
                                 gas.cost_quote(gas.usage().revert, book.mid()), 0.5, race_bps, true);
    std::printf("\nrouting: expected cost public $%.2f (best tolerance %.0f bps) vs private $%.2f (tip $%.2f) -> %s\n",
                d.expected_cost_public, d.slippage_bps, d.expected_cost_private, d.tip_usd,
                exec::to_string(d.route));
    return 0;
}
