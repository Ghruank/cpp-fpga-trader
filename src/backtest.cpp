// Strategy experiments on a full trading day.
//
//   backtest FILE signal|queue|latency|tune [--symbols A,B] [--threads N]
//
//   signal   does an imbalanced book predict the next move of the price?
//   queue    market making: honest queue positions against the usual shortcut
//   latency  the imbalance trade at reaction times from 0 to 10 ms
//   tune     choose the settings on the first half of the day, judge on the second
#include <atomic>
#include <cstdio>
#include <sstream>
#include <thread>

#include "args.hpp"
#include "mapped_file.hpp"
#include "sim/backtest.hpp"

namespace {

using namespace sim;

// The day in the sample data was a half day: trading ran from 9:30 to 13:00. The
// first and last five minutes are unlike the rest and are left out.
constexpr Time kFrom = at(9, 35), kMiddle = at(11, 15), kUntil = at(12, 55);

unsigned long long u(std::uint64_t v) { return v; }

// Runs `f(i)` for every i below `n` on several threads.
template <class F>
void parallel(std::size_t n, unsigned threads, F&& f) {
  std::atomic<std::size_t> next{0};
  std::vector<std::jthread> pool;
  for (unsigned t = 0; t < threads; ++t)
    pool.emplace_back([&] { for (std::size_t i; (i = next++) < n;) f(i); });
}

ImbalanceTaker::Config taker(int ratio, Time latency, Time hold) {
  ImbalanceTaker::Config c;
  c.trigger.enabled = true;
  c.trigger.ratio = static_cast<std::uint8_t>(ratio);
  c.trigger.max_position = 500;
  c.latency = latency;
  c.hold = hold;
  return c;
}

void signal(const std::vector<Tape>& tapes, unsigned threads) {
  constexpr std::size_t kBuckets = 10;
  constexpr Time kAhead[] = {1'000'000, 100'000'000, 1'000'000'000};
  struct Bucket { double n = 0, sum[3] = {}; };
  std::vector<std::array<Bucket, kBuckets>> all(tapes.size());
  std::vector<double> spreads(tapes.size());
  parallel(tapes.size(), threads, [&](std::size_t i) {
    Exchange exchange(tapes[i].locate, QueueModel::Exact);
    MidHistory mids;
    struct Sample { Time t; double mid; std::size_t bucket; };
    std::vector<Sample> samples;
    Time next = kFrom;
    double spread = 0;
    Driver driver(tapes[i], exchange, kFrom, kUntil, [&](Time now, const Quote& q, bool) {
      if (!q.bid_price || q.ask_price <= q.bid_price) return;
      mids.add(now, mid_of(q));
      if (now < next) return;  // one sample per 10 ms, so bursts do not dominate
      next = now + 10'000'000;
      const double imbalance = static_cast<double>(q.bid_shares) / (static_cast<double>(q.bid_shares) + q.ask_shares);
      samples.push_back({now, mid_of(q), std::min(kBuckets - 1, static_cast<std::size_t>(imbalance * kBuckets))});
      spread += (q.ask_price - q.bid_price) / 100.0;
    });
    driver.run();
    for (const Sample& s : samples) {
      Bucket& b = all[i][s.bucket];
      ++b.n;
      for (int h = 0; h < 3; ++h) b.sum[h] += 100 * (mids.at(s.t + kAhead[h]) - s.mid);
    }
    spreads[i] = samples.empty() ? 0 : spread / static_cast<double>(samples.size());
  });
  std::printf("Average move of the mid price in cents, by share of the best-price volume that is on the bid\n\n");
  std::printf("%-6s %7s |", "stock", "spread");
  for (std::size_t b = 0; b < kBuckets; ++b) std::printf(" %4zu-%zu%%", b * 10, b * 10 + 10);
  std::printf("   (after 1 s)\n");
  std::array<Bucket, kBuckets> total{};
  for (std::size_t i = 0; i < tapes.size(); ++i) {
    std::printf("%-6s %6.2fc |", tapes[i].symbol.c_str(), spreads[i]);
    for (std::size_t b = 0; b < kBuckets; ++b) {
      std::printf(" %+7.3f", all[i][b].n ? all[i][b].sum[2] / all[i][b].n : 0);
      total[b].n += all[i][b].n;
      for (int h = 0; h < 3; ++h) total[b].sum[h] += all[i][b].sum[h];
    }
    std::printf("\n");
  }
  constexpr const char* kNames[] = {"after 1 ms", "after 100 ms", "after 1 s"};
  std::printf("\nall stocks\n");
  for (int h = 0; h < 3; ++h) {
    std::printf("%-14s |", kNames[h]);
    for (const Bucket& b : total) std::printf(" %+7.3f", b.n ? b.sum[h] / b.n : 0);
    std::printf("\n");
  }
}

void header(const char* first) {
  std::printf("%-22s %8s %6s %9s %9s %9s %9s | markout c/share: %7s %7s %7s %7s\n", first, "orders",
              "hit%", "shares", "gross $", "fees $", "net $", "now", "100ms", "1s", "10s");
}
void row(const std::string& name, const Result& r) {
  std::printf("%-22s %8llu %6.1f %9llu %9.2f %9.2f %9.2f | %16s %+7.3f %+7.3f %+7.3f %+7.3f\n", name.c_str(),
              u(r.orders), 100 * r.hit_rate, u(r.shares), r.gross, r.fees, r.net, "", r.markout[0],
              r.markout[1], r.markout[2], r.markout[3]);
}

void queue(const std::vector<Tape>& tapes, unsigned threads) {
  std::vector<Result> exact(tapes.size()), naive(tapes.size());
  parallel(tapes.size() * 2, threads, [&](std::size_t k) {
    const std::size_t i = k / 2;
    const auto model = k % 2 ? QueueModel::Optimistic : QueueModel::Exact;
    (k % 2 ? naive : exact)[i] = run<MarketMaker>(tapes[i], {}, kFrom, kUntil, model);
  });
  Result a, b;
  header("market maker");
  for (std::size_t i = 0; i < tapes.size(); ++i) {
    row(tapes[i].symbol + " real queue", exact[i]);
    row(tapes[i].symbol + " shortcut", naive[i]);
    a += exact[i];
    b += naive[i];
  }
  std::printf("\n");
  row("ALL real queue", a);
  row("ALL shortcut", b);
}

void latency(const std::vector<Tape>& tapes, unsigned threads, int ratio, Time hold) {
  constexpr Time kLatencies[] = {0, 100, 500, 1'000, 2'000, 5'000, 10'000, 20'000, 50'000, 100'000,
                                 500'000, 1'000'000, 10'000'000};
  constexpr std::size_t n = std::size(kLatencies);
  std::vector<Result> results(n * tapes.size());
  parallel(results.size(), threads, [&](std::size_t k) {
    results[k] = run<ImbalanceTaker>(tapes[k % tapes.size()],
                                     taker(ratio, kLatencies[k / tapes.size()], hold), kFrom, kUntil);
  });
  std::printf("Imbalance trade, ratio %d, holding %.3f s\n\n", ratio, static_cast<double>(hold) / 1e9);
  header("latency");
  for (std::size_t l = 0; l < n; ++l) {
    Result total;
    for (std::size_t i = 0; i < tapes.size(); ++i) total += results[l * tapes.size() + i];
    char name[32];
    std::snprintf(name, sizeof name, "%.1f us", static_cast<double>(kLatencies[l]) / 1e3);
    row(name, total);
  }
}

void tune(const std::vector<Tape>& tapes, unsigned threads, Time lat) {
  struct Choice { int ratio; Time hold; };
  std::vector<Choice> grid;
  for (const int ratio : {2, 4, 8, 16, 32})
    for (const Time hold : {100'000'000ull, 1'000'000'000ull, 10'000'000'000ull, 60'000'000'000ull})
      grid.push_back({ratio, hold});
  std::vector<Result> results(grid.size() * tapes.size());
  parallel(results.size(), threads, [&](std::size_t k) {
    const Choice& c = grid[k / tapes.size()];
    results[k] = run<ImbalanceTaker>(tapes[k % tapes.size()], taker(c.ratio, lat, c.hold), kFrom, kMiddle);
  });
  std::printf("First half of the day (9:35-11:15), all stocks, latency %.1f us\n\n", static_cast<double>(lat) / 1e3);
  header("ratio, hold");
  std::size_t best = 0;
  std::vector<Result> totals(grid.size());
  for (std::size_t g = 0; g < grid.size(); ++g) {
    for (std::size_t i = 0; i < tapes.size(); ++i) totals[g] += results[g * tapes.size() + i];
    char name[32];
    std::snprintf(name, sizeof name, "%dx, %.1f s", grid[g].ratio, static_cast<double>(grid[g].hold) / 1e9);
    row(name, totals[g]);
    if (totals[g].net > totals[best].net) best = g;
  }
  std::vector<Result> second(tapes.size());
  parallel(tapes.size(), threads, [&](std::size_t i) {
    second[i] = run<ImbalanceTaker>(tapes[i], taker(grid[best].ratio, lat, grid[best].hold), kMiddle, kUntil);
  });
  Result total;
  for (const Result& r : second) total += r;
  std::printf("\nBest in the first half: %dx, %.1f s. The same settings in the second half (11:15-12:55):\n\n",
              grid[best].ratio, static_cast<double>(grid[best].hold) / 1e9);
  row("second half", total);
}

int run_all(Args args) {
  if (args.positional.size() != 2) throw std::invalid_argument("need FILE and an experiment");
  std::vector<std::string> symbols;
  std::istringstream list(args.str("symbols", "SPY,QQQ,IWM,AAPL,MSFT,NVDA,AMD,INTC,CSCO,TSLA,AMZN,GOOGL,F,T,PFE,BAC,SOFI,MU"));
  for (std::string s; std::getline(list, s, ',');) symbols.push_back(s);
  const auto threads = static_cast<unsigned>(args.num("threads", 8));
  const int ratio = static_cast<int>(args.num("ratio", 4));
  const auto hold = static_cast<Time>(args.num("hold-ms", 1000) * 1e6);
  const auto lat = static_cast<Time>(args.num("latency-ns", 1000));
  args.done();

  const MappedFile file(args.positional[0].c_str());
  const std::vector<Tape> tapes = Tape::load(file.bytes(), symbols);
  const std::string& what = args.positional[1];
  if (what == "signal") signal(tapes, threads);
  else if (what == "queue") queue(tapes, threads);
  else if (what == "latency") latency(tapes, threads, ratio, hold);
  else if (what == "tune") tune(tapes, threads, lat);
  else throw std::invalid_argument("unknown experiment: " + what);
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  return run_all(Args(argc, argv));
} catch (const std::exception& e) {
  std::fprintf(stderr, "backtest: %s\n", e.what());
  return 2;
}
