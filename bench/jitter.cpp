// Who is stealing our CPU? Spins on the clock and notes every time it jumps: for
// that long the core was doing something else, such as handling an interrupt.
//
//   jitter [--cpu N] [--seconds N]
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "args.hpp"
#include "cpu.hpp"
#include "histogram.hpp"
#include "tsc.hpp"

namespace {

// Interrupts this CPU has handled so far, by name.
std::map<std::string, std::uint64_t> interrupts(int cpu) {
  std::map<std::string, std::uint64_t> out;
  for (const char* path : {"/proc/interrupts", "/proc/softirqs"}) {
    std::ifstream in(path);
    std::string line, word;
    std::getline(in, line);
    std::istringstream head(line);
    int column = -1, columns = 0;
    for (; head >> word; ++columns)
      if (word == "CPU" + std::to_string(cpu)) column = columns;
    while (column >= 0 && std::getline(in, line)) {
      std::istringstream row(line);
      std::string name, rest;
      row >> name;
      std::uint64_t count = 0, value = 0;
      int i = 0;
      for (; i < columns && row >> value; ++i)
        if (i == column) count = value;
      row.clear();
      std::getline(row, rest);
      const auto text = rest.find_first_not_of(" ");
      out[name + (text == std::string::npos ? "" : " " + rest.substr(text))] += count;
    }
  }
  return out;
}

}  // namespace

int main(int argc, char** argv) try {
  Args args(argc, argv);
  const int cpu = static_cast<int>(args.num("cpu", 0));
  const double seconds = args.num("seconds", 5);
  args.done();
  pin_to_cpu(cpu);
  const double per_ns = tsc::ticks_per_ns();
  const auto before = interrupts(cpu);

  constexpr double kThresholdNs = 200;
  Histogram gaps;
  std::uint64_t lost = 0, last = tsc::now();
  const std::uint64_t start = last, end = start + static_cast<std::uint64_t>(seconds * 1e9 * per_ns);
  while (last < end) {
    const std::uint64_t now = tsc::now();
    if (static_cast<double>(now - last) > kThresholdNs * per_ns) {
      gaps.record(static_cast<std::uint64_t>(static_cast<double>(now - last) / per_ns));
      lost += now - last;
    }
    last = now;
  }

  const auto u = [](std::uint64_t v) { return static_cast<unsigned long long>(v); };
  std::printf("cpu %d: %llu interruptions longer than %.0f ns in %.0f s, %.3f%% of the time lost\n", cpu,
              u(gaps.count()), kThresholdNs, seconds,
              100.0 * static_cast<double>(lost) / static_cast<double>(end - start));
  std::printf("length in ns: p50 %llu  p90 %llu  p99 %llu  max %llu\n\nmeanwhile this CPU handled:\n",
              u(gaps.quantile(.5)), u(gaps.quantile(.9)), u(gaps.quantile(.99)), u(gaps.max()));
  std::vector<std::pair<std::uint64_t, std::string>> rows;
  for (const auto& [name, count] : interrupts(cpu)) {
    const auto it = before.find(name);
    const std::uint64_t n = count - (it == before.end() ? 0 : it->second);
    if (n) rows.push_back({n, name});
  }
  std::ranges::sort(rows, std::greater<>());
  for (std::size_t i = 0; i < std::min<std::size_t>(8, rows.size()); ++i)
    std::printf("%8llu  %s\n", u(rows[i].first), rows[i].second.c_str());
} catch (const std::exception& e) {
  std::fprintf(stderr, "jitter: %s\n", e.what());
  return 2;
}
