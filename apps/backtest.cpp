// SPDX-License-Identifier: MIT
// tidepool_backtest: run strategy scenarios over many seeds and print Markdown tables.
//
//   tidepool_backtest [--days N] [--seeds N] [--threads N] [--suite lp|exec|hedge|flow|hook|all]
//                     [--csv FILE]   (time series of the first seed of the first scenario)
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "tidepool/sim/backtest.hpp"

using namespace tidepool;
using namespace tidepool::sim;

namespace {

struct Scenario {
    std::string name;
    std::string description;
    BacktestConfig cfg;
};

struct Stat {
    double mean = 0, sd = 0;
};
Stat stat(const std::vector<BacktestReport>& rs, const std::function<double(const BacktestReport&)>& f) {
    Stat s;
    for (const auto& r : rs) s.mean += f(r);
    s.mean /= static_cast<double>(rs.size());
    for (const auto& r : rs) s.sd += (f(r) - s.mean) * (f(r) - s.mean);
    s.sd = rs.size() > 1 ? std::sqrt(s.sd / static_cast<double>(rs.size() - 1)) : 0.0;
    return s;
}
std::string fmt_usd(Stat s) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%s%.0f ± %.0f", s.mean < 0 ? "-" : "", std::fabs(s.mean), s.sd);
    return buf;
}
std::string fmt(Stat s, const char* f) {
    char a[32], b[32], buf[80];
    std::snprintf(a, sizeof a, f, s.mean);
    std::snprintf(b, sizeof b, f, s.sd);
    std::snprintf(buf, sizeof buf, "%s ± %s", a, b);
    return buf;
}

std::vector<BacktestReport> run_seeds(const BacktestConfig& base, int seeds, int threads) {
    std::vector<BacktestReport> out(static_cast<std::size_t>(seeds));
    std::atomic<int> next{0};
    std::vector<std::thread> pool;
    for (int t = 0; t < threads; ++t) {
        pool.emplace_back([&] {
            for (int i = next++; i < seeds; i = next++) {
                BacktestConfig c = base;
                c.seed = static_cast<std::uint64_t>(1000 + i);
                out[static_cast<std::size_t>(i)] = run_backtest(c);
            }
        });
    }
    for (auto& th : pool) th.join();
    return out;
}

std::vector<Scenario> lp_suite(double days) {
    BacktestConfig base;
    base.days = days;
    base.lp_enabled = true;
    base.arb_enabled = false;
    // The unhedged baselines carry ~300+ ETH of inventory by design; their loss limits are
    // lifted so the range logic can be compared on the full path (the worst-day column
    // shows what the production limits would have made of them).
    BacktestConfig unhedged = base;
    unhedged.hedge.enabled = false;
    unhedged.limits.max_abs_delta = 1e9;
    unhedged.limits.max_daily_loss = 1e12;
    unhedged.limits.max_drawdown = 1e12;

    Scenario s1{"static-unhedged", "fixed ±4% range, re-centre only when out of range, no hedge", unhedged};
    s1.cfg.range.mode = strategy::RangeParams::Mode::Static;
    s1.cfg.range.static_half_width_ticks = 400;
    s1.cfg.range.recenter_trigger = 1.0;

    Scenario s2{"adaptive-unhedged", "vol-scaled width (2.5σ over 8h), early re-centre, no hedge", unhedged};

    Scenario s3{"adaptive-unhedged-skew", "as above + inventory skew: ranges lean against held inventory", unhedged};
    s3.cfg.range.skew_coeff = 0.5;
    s3.cfg.range.skew_inventory_ref = 300;

    Scenario s4{"adaptive-hedged", "vol-scaled width + perp delta hedge (±1.5 ETH band)", base};
    return {s1, s2, s3, s4};
}

std::vector<Scenario> exec_suite(double days) {
    BacktestConfig base;
    base.days = days;
    base.lp_enabled = true;
    base.arb_enabled = true;
    base.range.mode = strategy::RangeParams::Mode::VolAdaptive;

    Scenario wide{"public-50bp", "public mempool, 50 bps slippage tolerance", base};
    wide.cfg.exec_mode = ExecMode::NaivePublic;
    wide.cfg.naive_slippage_bps = 50;
    Scenario tight{"public-5bp", "public mempool, 5 bps slippage tolerance", base};
    tight.cfg.exec_mode = ExecMode::NaivePublic;
    tight.cfg.naive_slippage_bps = 5;
    Scenario m{"mev-aware", "pre-trade simulation; private bundle vs. public chosen per order by expected cost", base};
    m.cfg.exec_mode = ExecMode::MevAware;
    return {wide, tight, m};
}

std::vector<Scenario> hedge_suite(double days) {
    BacktestConfig base;
    base.days = days;
    base.arb_enabled = false;
    std::vector<Scenario> out;
    for (double band : {0.5, 1.5, 4.0, 10.0, 25.0}) {
        char name[32], desc[96];
        std::snprintf(name, sizeof name, "band-%.1f-ETH", band);
        std::snprintf(desc, sizeof desc, "adaptive range, perp hedge re-trades when |delta| > %.1f ETH", band);
        Scenario sc{name, desc, base};
        sc.cfg.hedge.band = band;
        out.push_back(sc);
    }
    return out;
}

std::vector<Scenario> flow_suite(double days) {
    BacktestConfig base;
    base.days = days;
    base.arb_enabled = false;
    std::vector<Scenario> out;
    for (double tpb : {1.5, 3.0, 6.0, 12.0}) {
        char name[32], desc[112];
        std::snprintf(name, sizeof name, "noise-x%.1f", tpb / 3.0);
        std::snprintf(desc, sizeof desc, "adaptive + hedged LP, %.1f uninformed swaps per block (median $5k)", tpb);
        Scenario sc{name, desc, base};
        sc.cfg.noise.trades_per_block = tpb;
        out.push_back(sc);
    }
    return out;
}

std::vector<Scenario> hook_suite(double days) {
    BacktestConfig base;
    base.days = days;
    base.lp_enabled = true;
    base.arb_enabled = false;
    base.fee_pips = 500;
    Scenario a{"static-fee-5bp", "pool fee fixed at 0.05%", base};
    Scenario b{"dynamic-fee-hook", "v4-style hook: fee = 5 bp x (1 + realised vol / ref), capped at 1%", base};
    b.cfg.dynamic_fee_hook = true;
    return {a, b};
}

void print_lp_table(const std::vector<Scenario>& sc, const std::vector<std::vector<BacktestReport>>& res) {
    std::printf("| scenario | net P&L | fees | LVR | rebalance swaps | gas+tips | hedge cost | funding | directional | rebalances | in range | avg abs delta (ETH) | worst day | max DD |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|---|---|---|\n");
    for (std::size_t i = 0; i < sc.size(); ++i) {
        const auto& r = res[i];
        std::printf("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n", sc[i].name.c_str(),
                    fmt_usd(stat(r, [](auto& x) { return x.lp.net_pnl_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return x.lp.fees_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return -x.lp.lvr_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return -x.lp.rebalance_swap_cost_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return -(x.lp.gas_usd + x.lp.tips_usd); })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return -x.lp.hedge_cost_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return -x.lp.funding_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return x.lp.directional_usd; })).c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.lp.rebalances); }), "%.0f").c_str(),
                    fmt(stat(r, [](auto& x) { return 100 * x.lp.time_in_range; }), "%.0f%%").c_str(),
                    fmt(stat(r, [](auto& x) { return x.lp.avg_abs_unhedged_delta; }), "%.1f").c_str(),
                    fmt_usd(stat(r, [](auto& x) { return -x.lp.worst_day_usd; })).c_str(),
                    fmt_usd(stat(r, [](auto& x) { return x.lp.max_drawdown_usd; })).c_str());
    }
}

void print_exec_table(const std::vector<Scenario>& sc, const std::vector<std::vector<BacktestReport>>& res) {
    std::printf("| scenario | arb attempts | filled | losing fills | reverted | front-run / sandwiched | lost race / not incl. | arb P&L | capture vs. estimate | gas + tips | LP swaps sandwiched |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|---|\n");
    for (std::size_t i = 0; i < sc.size(); ++i) {
        const auto& r = res[i];
        std::printf("| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n", sc[i].name.c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.arb.attempts); }), "%.0f").c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.arb.filled); }), "%.0f").c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.arb.losing_fills); }), "%.0f").c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.arb.reverted); }), "%.0f").c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.arb.sandwiched + x.arb.front_run); }), "%.0f").c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.arb.lost_race + x.arb.not_included); }), "%.0f").c_str(),
                    fmt_usd(stat(r, [](auto& x) { return x.arb.realized_pnl_usd; })).c_str(),
                    fmt(stat(r, [](auto& x) { return 100 * x.arb.capture(); }), "%.0f%%").c_str(),
                    fmt_usd(stat(r, [](auto& x) { return x.arb.gas_usd + x.arb.revert_gas_usd + x.arb.tips_usd; })).c_str(),
                    fmt(stat(r, [](auto& x) { return double(x.lp.swaps_sandwiched); }), "%.1f").c_str());
    }
}

void print_context(const std::vector<BacktestReport>& r) {
    std::printf("\nMarket context (mean over seeds): pool volume $%.1fM/day, of which arbitrage $%.1fM/day; "
                "start %.0f -> end %.0f ± %.0f; %.2fs per run\n",
                stat(r, [](auto& x) { return x.pool_volume_usd / x.days / 1e6; }).mean,
                stat(r, [](auto& x) { return (x.competitor_arb_volume_usd + x.arb.volume_usd) / x.days / 1e6; }).mean,
                r.front().start_price, stat(r, [](auto& x) { return x.end_price; }).mean,
                stat(r, [](auto& x) { return x.end_price; }).sd,
                stat(r, [](auto& x) { return x.wall_seconds; }).mean);
}

void write_csv(const std::string& path, const BacktestReport& r) {
    std::ofstream f(path);
    f << "hours,cex_mid,pool_price,lp_net_pnl,arb_pnl,unhedged_delta,tick_lower,tick_upper,in_range\n";
    for (const auto& s : r.series)
        f << s.hours << ',' << s.cex_mid << ',' << s.pool_price << ',' << s.lp_net_pnl << ',' << s.arb_pnl << ','
          << s.unhedged_delta << ',' << s.lower << ',' << s.upper << ',' << s.in_range << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    double days = 2.0;
    int seeds = 8;
    int threads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    std::string suite = "all", csv;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--days") days = std::stod(next());
        else if (a == "--seeds") seeds = std::stoi(next());
        else if (a == "--threads") threads = std::stoi(next());
        else if (a == "--suite") suite = next();
        else if (a == "--csv") csv = next();
        else {
            std::fprintf(stderr, "usage: %s [--days N] [--seeds N] [--threads N] [--suite lp|exec|hedge|flow|hook|all] [--csv FILE]\n", argv[0]);
            return 2;
        }
    }
    std::printf("tidepool backtest: %d seeds x %.1f days per scenario (synthetic market; see README)\n", seeds, days);

    bool csv_written = false;
    auto run_suite = [&](const char* title, const std::vector<Scenario>& sc, bool exec_table) {
        std::printf("\n## %s\n\n", title);
        for (const auto& s : sc) std::printf("- **%s**: %s\n", s.name.c_str(), s.description.c_str());
        std::printf("\n");
        std::vector<std::vector<BacktestReport>> res;
        for (const auto& s : sc) {
            res.push_back(run_seeds(s.cfg, seeds, threads));
            if (!csv.empty() && !csv_written) {
                write_csv(csv, res.back().front());
                csv_written = true;
            }
        }
        if (exec_table) print_exec_table(sc, res);
        else print_lp_table(sc, res);
        print_context(res.front());
        if (!exec_table) {
            const double limit = BacktestConfig{}.limits.max_daily_loss;
            std::printf("seeds whose worst day exceeded the default $%.0fk daily loss limit:", limit / 1e3);
            for (std::size_t i = 0; i < sc.size(); ++i) {
                int n = 0;
                for (const auto& r : res[i]) n += r.lp.worst_day_usd > limit;
                std::printf(" %s %d/%zu%s", sc[i].name.c_str(), n, res[i].size(), i + 1 < sc.size() ? ";" : "\n");
            }
        }
        for (std::size_t i = 0; i < sc.size(); ++i)
            for (const auto& r : res[i])
                if (r.risk.killed)
                    std::printf("note: kill switch tripped in %s seed %llu (%s)\n", sc[i].name.c_str(),
                                static_cast<unsigned long long>(r.seed), r.risk.kill_reason.c_str());
    };

    if (suite == "lp" || suite == "all") run_suite("LP range management and hedging", lp_suite(days), false);
    if (suite == "exec" || suite == "all") run_suite("Execution: naive vs. MEV-aware (arb desk + LP book)", exec_suite(days), true);
    if (suite == "hedge" || suite == "all") run_suite("Hedge band: cost vs. residual risk", hedge_suite(days), false);
    if (suite == "flow" || suite == "all") run_suite("Uninformed flow: when do fees beat LVR?", flow_suite(days), false);
    if (suite == "hook" || suite == "all") run_suite("v4 hook: static vs. volatility-scaled LP fee", hook_suite(days), false);
    return 0;
}
