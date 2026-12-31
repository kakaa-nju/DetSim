#ifndef DETSIM_SEARCH_CONFIG_H
#define DETSIM_SEARCH_CONFIG_H

#include <cstdint>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>

namespace detsim::search {

enum class PorMode { None, Ample };

struct CrashConfig {
  bool enabled = false;
  bool clean = true;
  bool power_loss = false;
  std::vector<int> nodes;
  uint32_t max_crashes = 1;
  int64_t restart_delay_ms = 100;
};

struct NetworkFaultConfig {
  bool enabled = false;
  bool symmetric = true;
  bool allow_heal = true;
  bool tcp_write_eagain = false;
  std::vector<int> nodes;
  uint32_t max_partitions = 1;
};

struct SearchConfig {
  int fault_budget = -1; // -1 = unlimited
  PorMode por = PorMode::None;
  bool macro_step = false;
  int macro_step_limit = 64;
  bool symmetry = false;
  bool mt_canonical = false;
  int mt_inner_step_limit = 64;
  std::set<int> mt_expose_threads;
  bool idle_suppress = false;
  int64_t idle_poll_threshold_ms = 100;
  int thread_stack_kb = 0; // 0 = disabled
  int64_t step_timeout_ms = 0; // 0 = disabled; >0 enables guest spin/hang watchdog
  CrashConfig crash;
  NetworkFaultConfig net_fault;
};

const SearchConfig& search_config();
void configure_search_config(const nlohmann::json& root_cfg);
std::string search_config_identity();

} // namespace detsim::search

#endif // DETSIM_SEARCH_CONFIG_H
