#include "search/search_config.h"

#include <charconv>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>

namespace detsim::search {
namespace {

SearchConfig g_config;

int64_t parse_env_int(const char* name, const char* value, int64_t min_val,
                      int64_t max_val) {
  std::string_view text(value);
  if (text.empty()) {
    throw std::runtime_error(std::string("Empty value for env ") + name);
  }
  int64_t parsed = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size() ||
      parsed < min_val || parsed > max_val) {
    throw std::runtime_error(std::string("Invalid integer for env ") + name +
                             ": " + std::string(text));
  }
  return parsed;
}

bool parse_env_bool(const char* name, const char* value) {
  std::string_view text(value);
  if (text == "1" || text == "true" || text == "on" || text == "yes")
    return true;
  if (text == "0" || text == "false" || text == "off" || text == "no")
    return false;
  throw std::runtime_error(std::string("Invalid boolean for env ") + name +
                           ": " + std::string(text));
}

PorMode parse_por_mode(std::string_view text, const char* source) {
  if (text == "none") return PorMode::None;
  if (text == "ample") return PorMode::Ample;
  throw std::runtime_error(std::string("Invalid ") + source +
                           ": expected 'none' or 'ample', got '" +
                           std::string(text) + "'");
}

const char* por_mode_name(PorMode mode) {
  switch (mode) {
    case PorMode::None: return "none";
    case PorMode::Ample: return "ample";
  }
  return "none";
}

void check_allowed_keys(const nlohmann::json& obj, const char* section,
                        const std::set<std::string>& allowed) {
  if (!obj.is_object())
    throw std::runtime_error(std::string(section) + " must be a JSON object");
  for (const auto& item : obj.items()) {
    if (!allowed.count(item.key())) {
      throw std::runtime_error(std::string("Unknown ") + section +
                               " key: " + item.key());
    }
  }
}

int64_t json_int_in_range(const nlohmann::json& val, const char* name,
                          int64_t min_val, int64_t max_val) {
  if (!val.is_number_integer())
    throw std::runtime_error(std::string(name) + " must be an integer");
  if (val.is_number_unsigned()) {
    uint64_t u = val.get<uint64_t>();
    if (min_val > 0 && u < static_cast<uint64_t>(min_val))
      throw std::runtime_error(std::string(name) + " out of range");
    if (max_val < 0 || u > static_cast<uint64_t>(max_val))
      throw std::runtime_error(std::string(name) + " out of range");
    return static_cast<int64_t>(u);
  }
  int64_t s = val.get<int64_t>();
  if (s < min_val || s > max_val)
    throw std::runtime_error(std::string(name) + " out of range");
  return s;
}

bool json_bool(const nlohmann::json& val, const char* name) {
  if (!val.is_boolean())
    throw std::runtime_error(std::string(name) + " must be a boolean");
  return val.get<bool>();
}

std::string json_string(const nlohmann::json& val, const char* name) {
  if (!val.is_string())
    throw std::runtime_error(std::string(name) + " must be a string");
  return val.get<std::string>();
}

} // namespace

const SearchConfig& search_config() { return g_config; }

void configure_search_config(const nlohmann::json& root_cfg) {
  if (!root_cfg.is_object())
    throw std::runtime_error("Root configuration must be a JSON object");

  SearchConfig next;

  if (root_cfg.contains("FaultBudget")) {
    next.fault_budget = static_cast<int>(json_int_in_range(
        root_cfg.at("FaultBudget"), "FaultBudget", -1,
        std::numeric_limits<int>::max()));
  }

  if (root_cfg.contains("ThreadStackKB")) {
    next.thread_stack_kb = static_cast<int>(json_int_in_range(
        root_cfg.at("ThreadStackKB"), "ThreadStackKB", 0,
        std::numeric_limits<int>::max()));
  }

  if (root_cfg.contains("StepTimeoutMs")) {
    next.step_timeout_ms = json_int_in_range(
        root_cfg.at("StepTimeoutMs"), "StepTimeoutMs", 0,
        std::numeric_limits<int64_t>::max());
  }

  if (root_cfg.contains("Search")) {
    const auto& s = root_cfg.at("Search");
    check_allowed_keys(s, "Search",
                       {"por", "macro_step", "macro_step_limit", "symmetry", "step_timeout_ms"});
    if (s.contains("por"))
      next.por = parse_por_mode(json_string(s.at("por"), "Search.por"),
                                "Search.por");
    if (s.contains("macro_step"))
      next.macro_step = json_bool(s.at("macro_step"), "Search.macro_step");
    if (s.contains("macro_step_limit"))
      next.macro_step_limit = static_cast<int>(json_int_in_range(
          s.at("macro_step_limit"), "Search.macro_step_limit", 1,
          std::numeric_limits<int>::max()));
    if (s.contains("symmetry"))
      next.symmetry = json_bool(s.at("symmetry"), "Search.symmetry");
    if (s.contains("step_timeout_ms"))
      next.step_timeout_ms = json_int_in_range(
          s.at("step_timeout_ms"), "Search.step_timeout_ms", 0,
          std::numeric_limits<int64_t>::max());
  }

  if (root_cfg.contains("Multithread")) {
    const auto& mt = root_cfg.at("Multithread");
    check_allowed_keys(mt, "Multithread",
                       {"canonicalize", "inner_step_limit", "expose_threads",
                        "idle_suppress", "idle_poll_threshold_ms"});
    if (mt.contains("canonicalize"))
      next.mt_canonical =
          json_bool(mt.at("canonicalize"), "Multithread.canonicalize");
    if (mt.contains("inner_step_limit"))
      next.mt_inner_step_limit = static_cast<int>(json_int_in_range(
          mt.at("inner_step_limit"), "Multithread.inner_step_limit", 1,
          std::numeric_limits<int>::max()));
    if (mt.contains("expose_threads")) {
      const auto& arr = mt.at("expose_threads");
      if (!arr.is_array())
        throw std::runtime_error("Multithread.expose_threads must be an array");
      for (const auto& entry : arr) {
        next.mt_expose_threads.insert(static_cast<int>(json_int_in_range(
            entry, "Multithread.expose_threads entry", 0,
            std::numeric_limits<int>::max())));
      }
    }
    if (mt.contains("idle_suppress"))
      next.idle_suppress =
          json_bool(mt.at("idle_suppress"), "Multithread.idle_suppress");
    if (mt.contains("idle_poll_threshold_ms"))
      next.idle_poll_threshold_ms = json_int_in_range(
          mt.at("idle_poll_threshold_ms"), "Multithread.idle_poll_threshold_ms",
          0, std::numeric_limits<int64_t>::max());
  }

  if (root_cfg.contains("CrashRestart")) {
    const auto& cr = root_cfg.at("CrashRestart");
    check_allowed_keys(cr, "CrashRestart",
                       {"enabled", "clean", "power_loss", "nodes",
                        "max_crashes", "restart_delay_ms"});
    if (cr.contains("enabled"))
      next.crash.enabled = json_bool(cr.at("enabled"), "CrashRestart.enabled");
    if (cr.contains("clean"))
      next.crash.clean = json_bool(cr.at("clean"), "CrashRestart.clean");
    if (cr.contains("power_loss"))
      next.crash.power_loss =
          json_bool(cr.at("power_loss"), "CrashRestart.power_loss");
    if (cr.contains("nodes")) {
      const auto& arr = cr.at("nodes");
      if (!arr.is_array())
        throw std::runtime_error("CrashRestart.nodes must be an array");
      for (const auto& entry : arr) {
        next.crash.nodes.push_back(static_cast<int>(
            json_int_in_range(entry, "CrashRestart.nodes entry", 0, NP - 1)));
      }
    }
    if (cr.contains("max_crashes"))
      next.crash.max_crashes = static_cast<uint32_t>(json_int_in_range(
          cr.at("max_crashes"), "CrashRestart.max_crashes", 0,
          std::numeric_limits<uint32_t>::max()));
    if (cr.contains("restart_delay_ms"))
      next.crash.restart_delay_ms = json_int_in_range(
          cr.at("restart_delay_ms"), "CrashRestart.restart_delay_ms", 0,
          std::numeric_limits<int64_t>::max());
  }

  if (root_cfg.contains("NetworkFault")) {
    const auto& nf = root_cfg.at("NetworkFault");
    check_allowed_keys(nf, "NetworkFault",
                       {"enabled", "symmetric", "allow_heal", "tcp_write_eagain", "nodes", "max_partitions"});
    if (nf.contains("enabled"))
      next.net_fault.enabled = json_bool(nf.at("enabled"), "NetworkFault.enabled");
    if (nf.contains("symmetric"))
      next.net_fault.symmetric = json_bool(nf.at("symmetric"), "NetworkFault.symmetric");
    if (nf.contains("allow_heal"))
      next.net_fault.allow_heal = json_bool(nf.at("allow_heal"), "NetworkFault.allow_heal");
    if (nf.contains("tcp_write_eagain"))
      next.net_fault.tcp_write_eagain = json_bool(nf.at("tcp_write_eagain"), "NetworkFault.tcp_write_eagain");
    if (nf.contains("nodes")) {
      const auto& arr = nf.at("nodes");
      if (!arr.is_array())
        throw std::runtime_error("NetworkFault.nodes must be an array");
      for (const auto& entry : arr) {
        next.net_fault.nodes.push_back(static_cast<int>(
            json_int_in_range(entry, "NetworkFault.nodes entry", 0, NP - 1)));
      }
    }
    if (nf.contains("max_partitions"))
      next.net_fault.max_partitions = static_cast<uint32_t>(json_int_in_range(
          nf.at("max_partitions"), "NetworkFault.max_partitions", 0,
          std::numeric_limits<uint32_t>::max()));
  }

  // Environment variable overrides
  if (const char* v = std::getenv("DETSIM_FAULT_BUDGET"); v && *v) {
    next.fault_budget = static_cast<int>(parse_env_int(
        "DETSIM_FAULT_BUDGET", v, -1, std::numeric_limits<int>::max()));
  }
  if (const char* v = std::getenv("DETSIM_POR"); v && *v) {
    next.por = parse_por_mode(v, "DETSIM_POR");
  }
  if (const char* v = std::getenv("DETSIM_MACRO_STEP"); v && *v) {
    next.macro_step = parse_env_bool("DETSIM_MACRO_STEP", v);
  }
  if (const char* v = std::getenv("DETSIM_MACRO_STEP_LIMIT"); v && *v) {
    next.macro_step_limit = static_cast<int>(parse_env_int(
        "DETSIM_MACRO_STEP_LIMIT", v, 1, std::numeric_limits<int>::max()));
  }
  if (const char* v = std::getenv("DETSIM_SYMMETRY"); v && *v) {
    next.symmetry = parse_env_bool("DETSIM_SYMMETRY", v);
  }
  if (const char* v = std::getenv("DETSIM_MT_CANONICAL"); v && *v) {
    next.mt_canonical = parse_env_bool("DETSIM_MT_CANONICAL", v);
  }
  if (const char* v = std::getenv("DETSIM_MT_INNER_STEP_LIMIT"); v && *v) {
    next.mt_inner_step_limit = static_cast<int>(parse_env_int(
        "DETSIM_MT_INNER_STEP_LIMIT", v, 1, std::numeric_limits<int>::max()));
  }
  if (const char* v = std::getenv("DETSIM_IDLE_SUPPRESS"); v && *v) {
    next.idle_suppress = parse_env_bool("DETSIM_IDLE_SUPPRESS", v);
  }
  if (const char* v = std::getenv("DETSIM_IDLE_POLL_THRESHOLD_MS"); v && *v) {
    next.idle_poll_threshold_ms = parse_env_int(
        "DETSIM_IDLE_POLL_THRESHOLD_MS", v, 0,
        std::numeric_limits<int64_t>::max());
  }
  if (const char* v = std::getenv("DETSIM_THREAD_STACK_KB"); v && *v) {
    next.thread_stack_kb = static_cast<int>(parse_env_int(
        "DETSIM_THREAD_STACK_KB", v, 0, std::numeric_limits<int>::max()));
  }
  if (const char* v = std::getenv("DETSIM_STEP_TIMEOUT_MS"); v && *v) {
    next.step_timeout_ms = parse_env_int(
        "DETSIM_STEP_TIMEOUT_MS", v, 0, std::numeric_limits<int64_t>::max());
  }
  if (const char* v = std::getenv("DETSIM_TCP_WRITE_EAGAIN"); v && *v) {
    next.net_fault.tcp_write_eagain = parse_env_bool("DETSIM_TCP_WRITE_EAGAIN", v);
  }

  g_config = std::move(next);
}

std::string search_config_identity() {
  nlohmann::json id{
      {"fault_budget", g_config.fault_budget},
      {"por", por_mode_name(g_config.por)},
      {"macro_step", g_config.macro_step},
      {"macro_step_limit", g_config.macro_step_limit},
      {"symmetry", g_config.symmetry},
      {"mt_canonical", g_config.mt_canonical},
      {"mt_inner_step_limit", g_config.mt_inner_step_limit},
      {"mt_expose_threads", g_config.mt_expose_threads},
      {"idle_suppress", g_config.idle_suppress},
      {"idle_poll_threshold_ms", g_config.idle_poll_threshold_ms},
      {"thread_stack_kb", g_config.thread_stack_kb},
      {"step_timeout_ms", g_config.step_timeout_ms},
      {"crash",
       {{"enabled", g_config.crash.enabled},
        {"clean", g_config.crash.clean},
        {"power_loss", g_config.crash.power_loss},
        {"nodes", g_config.crash.nodes},
        {"max_crashes", g_config.crash.max_crashes},
        {"restart_delay_ms", g_config.crash.restart_delay_ms}}},
      {"net_fault",
       {{"enabled", g_config.net_fault.enabled},
        {"symmetric", g_config.net_fault.symmetric},
        {"allow_heal", g_config.net_fault.allow_heal},
        {"tcp_write_eagain", g_config.net_fault.tcp_write_eagain},
        {"nodes", g_config.net_fault.nodes},
        {"max_partitions", g_config.net_fault.max_partitions}}}};
  return id.dump();
}

} // namespace detsim::search
