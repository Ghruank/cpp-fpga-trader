// Minimal "--name value" command line options.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

class Args {
 public:
  Args(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
      const std::string a = argv[i];
      if (!a.starts_with("--")) { positional.push_back(a); continue; }
      if (i + 1 >= argc) throw std::invalid_argument("missing value for " + a);
      options_[a.substr(2)] = argv[++i];
    }
  }

  std::string str(const std::string& name, const std::string& fallback) {
    used_[name] = true;
    const auto it = options_.find(name);
    return it == options_.end() ? fallback : it->second;
  }
  double num(const std::string& name, double fallback) {
    const std::string s = str(name, "");
    return s.empty() ? fallback : std::stod(s);
  }
  // "HH:MM:SS" as nanoseconds since midnight.
  std::uint64_t time(const std::string& name, std::uint64_t fallback) {
    const std::string s = str(name, "");
    if (s.empty()) return fallback;
    unsigned h, m, sec;
    if (std::sscanf(s.c_str(), "%u:%u:%u", &h, &m, &sec) != 3)
      throw std::invalid_argument("--" + name + " needs HH:MM:SS");
    return (h * 3600ull + m * 60 + sec) * 1'000'000'000;
  }
  // Call once every option has been read, so that a typo is an error.
  void done() const {
    for (const auto& [name, value] : options_)
      if (!used_.contains(name)) throw std::invalid_argument("unknown option --" + name);
  }

  std::vector<std::string> positional;

 private:
  std::map<std::string, std::string> options_;
  std::map<std::string, bool> used_;
};
