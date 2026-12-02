/**
 * @file        core/logging.cpp
 * @brief       Logging infrastructure implementation
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <spdlog/details/file_helper.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <toml++/toml.hpp>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/platform/env.h>

#if REX_PLATFORM_WIN32
#include <spdlog/sinks/msvc_sink.h>
#else
#include <spdlog/sinks/stdout_sinks.h>
#endif

REXCVAR_DEFINE_STRING(log_level, "info", "Log",
                      "Global log level: trace, debug, info, warn, error, critical, off")
    .allowed({"trace", "debug", "info", "warn", "error", "critical", "off"});

REXCVAR_DEFINE_STRING(log_file, "", "Log", "Log file path (empty = auto sequential naming)");

REXCVAR_DEFINE_BOOL(log_verbose, false, "Log", "Enable verbose logging (sets level to trace)")
    .debug_only();

REXCVAR_DEFINE_BOOL(log_noisy, false, "Log", "Enable noisy/high-frequency log macros");

REXCVAR_DEFINE_INT32(log_flush_interval, 0, "Log", "Periodic flush interval in seconds (0 = off)")
    .range(0, 60)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_max_size_mb, 0, "Log",
                     "Log file size cap in MB: a full file is renamed <name>.1<ext> (older copies "
                     "shift up) and a new one started (0 = no cap)")
    .range(0, 4096)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_max_files, 2, "Log",
                     "With log_max_size_mb: the files a log keeps, the one being written included")
    .range(1, 20)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex {

namespace {

std::atomic<LogTextFilter> g_text_filter{nullptr};

// The line through the filter (SetLogTextFilter), in place.
void FilterLine(spdlog::memory_buf_t& line) {
  const LogTextFilter filter = g_text_filter.load(std::memory_order_acquire);
  if (!filter) return;
  std::string out;
  if (!filter(std::string_view(line.data(), line.size()), out)) return;
  line.clear();
  line.append(out.data(), out.data() + out.size());
}

// The log file. Opened by the first line written to it, so a session that logs nothing
// (log_level = off) creates no file; capped at max_bytes (0 = none) by rotating over max_files
// files (name.log, name.1.log, ...); Clear() deletes them, and the next line starts a new file.
// Every file starts with the header line.
class LogFileSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  LogFileSink(std::filesystem::path path, uint64_t max_bytes, uint32_t max_files,
              std::string header)
      : path_(std::move(path)),
        max_bytes_(max_bytes),
        max_files_(std::max<uint32_t>(1, max_files)),
        header_(std::move(header)) {}

  // The file and its rotated copies (as many as a cap keeps; the file alone without one).
  std::vector<std::filesystem::path> Paths() const {
    std::vector<std::filesystem::path> paths{path_};
    if (max_bytes_ > 0) {
      for (uint32_t i = 1; i < max_files_; ++i) paths.push_back(Rotated(i));
    }
    return paths;
  }

  void Clear() {
    std::lock_guard lock(mutex_);
    file_.close();
    open_ = false;
    failed_ = false;
    size_ = 0;
    std::error_code ec;
    for (const auto& path : Paths()) std::filesystem::remove(path, ec);
  }

 protected:
  void sink_it_(const spdlog::details::log_msg& msg) override {
    if (!Open()) return;
    spdlog::memory_buf_t formatted;
    formatter_->format(msg, formatted);
    FilterLine(formatted);
    if (max_bytes_ > 0 && size_ > 0 && size_ + formatted.size() > max_bytes_) Rotate();
    if (!open_) return;
    file_.write(formatted);
    size_ += formatted.size();
  }

  void flush_() override {
    if (open_) file_.flush();
  }

 private:
  std::filesystem::path Rotated(uint32_t index) const {
    std::filesystem::path name = path_.stem();
    name += "." + std::to_string(index);
    name += path_.extension();
    return path_.parent_path() / name;
  }

  // The file's folder is made as it opens (file_helper). A file that cannot be opened is not
  // tried again until Clear().
  bool Open() {
    if (open_) return true;
    if (failed_) return false;
    try {
      file_.open(path_.string(), false);
      size_ = file_.size();
    } catch (const spdlog::spdlog_ex&) {
      failed_ = true;
      return false;
    }
    open_ = true;
    WriteHeader();
    return true;
  }

  void WriteHeader() {
    if (header_.empty()) return;
    spdlog::details::log_msg msg(spdlog::source_loc{}, "core", spdlog::level::info, header_);
    spdlog::memory_buf_t formatted;
    formatter_->format(msg, formatted);
    FilterLine(formatted);
    file_.write(formatted);
    size_ += formatted.size();
  }

  // name.(n-2) -> name.(n-1), ..., name -> name.1, then a new name. A copy that cannot be renamed
  // (another program has it open) is left; the file is started anew either way, so the cap holds.
  void Rotate() {
    file_.close();
    std::error_code ec;
    for (uint32_t i = max_files_ - 1; i > 0; --i) {
      const std::filesystem::path from = i == 1 ? path_ : Rotated(i - 1);
      if (!std::filesystem::exists(from, ec)) continue;
      std::filesystem::remove(Rotated(i), ec);
      std::filesystem::rename(from, Rotated(i), ec);
    }
    try {
      file_.open(path_.string(), true);
    } catch (const spdlog::spdlog_ex&) {
      open_ = false;
      failed_ = true;
      return;
    }
    size_ = 0;
    WriteHeader();
  }

  std::filesystem::path path_;
  uint64_t max_bytes_;
  uint32_t max_files_;
  std::string header_;
  spdlog::details::file_helper file_;
  bool open_ = false;
  bool failed_ = false;
  uint64_t size_ = 0;
};

std::vector<LogCategoryEntry> g_registry;
spdlog::sink_ptr g_console_sink;
spdlog::sink_ptr g_file_sink;
std::shared_ptr<LogFileSink> g_log_file;
spdlog::sink_ptr g_early_sink;
std::vector<spdlog::sink_ptr> g_extra_sinks;
bool g_early_initialized = false;
bool g_initialized = false;
std::mutex g_mutex;
LogConfig g_config;

std::optional<int> RunNumber(const std::filesystem::path& file, std::string_view prefix) {
  if (file.extension() != ".log") {
    return std::nullopt;
  }
  std::string stem = file.stem().string();
  if (!stem.starts_with(prefix)) {
    return std::nullopt;
  }
  std::string_view digits(stem);
  digits.remove_prefix(prefix.size());
  digits = digits.substr(0, digits.find('.'));
  int number = 0;
  auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
  if (ec != std::errc() || ptr != digits.data() + digits.size()) {
    return std::nullopt;
  }
  return number;
}

void PruneLogDirectory(const std::filesystem::path& logs_dir, std::string_view app_name,
                       uint64_t budget_bytes) {
  std::string prefix = std::string(app_name) + "_";
  std::map<int, std::vector<std::filesystem::path>> runs;
  uint64_t total = 0;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(logs_dir, ec)) {
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    auto run = RunNumber(entry.path(), prefix);
    if (!run) {
      continue;
    }
    uint64_t bytes = entry.file_size(ec);
    if (ec) {
      continue;
    }
    runs[*run].push_back(entry.path());
    total += bytes;
  }
  for (const auto& [run, files] : runs) {
    if (total <= budget_bytes) {
      break;
    }
    for (const auto& file : files) {
      uint64_t bytes = std::filesystem::file_size(file, ec);
      if (!ec && std::filesystem::remove(file, ec)) {
        total -= bytes;
      }
    }
  }
}

// The folder is made with the file, by its first line (LogFileSink).
std::filesystem::path NextSequentialLogPath(const std::filesystem::path& logs_dir,
                                            std::string_view app_name) {
  std::error_code ec;
  std::string prefix = std::string(app_name) + "_";
  int max_seq = 0;
  for (const auto& entry : std::filesystem::directory_iterator(logs_dir, ec)) {
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    if (auto run = RunNumber(entry.path(), prefix)) {
      max_seq = std::max(max_seq, *run);
    }
  }
  return logs_dir / fmt::format("{}_{:03d}.log", app_name, max_seq + 1);
}

std::vector<spdlog::sink_ptr> BuildDefaultSinks() {
  std::vector<spdlog::sink_ptr> sinks;
  if (g_early_sink)
    sinks.push_back(g_early_sink);
  if (g_console_sink)
    sinks.push_back(g_console_sink);
  if (g_file_sink)
    sinks.push_back(g_file_sink);
  for (auto& s : g_extra_sinks)
    sinks.push_back(s);
  return sinks;
}

// Build sinks for a specific category (handles per-category sinks from config)
std::vector<spdlog::sink_ptr> BuildCategorySinks(const std::string& name) {
  auto it = g_config.category_sinks.find(name);
  if (it != g_config.category_sinks.end()) {
    if (g_config.category_sinks_exclusive) {
      // Replace default sinks entirely
      return it->second;
    }
    // Additive: default sinks + category-specific sinks
    auto sinks = BuildDefaultSinks();
    for (auto& s : it->second)
      sinks.push_back(s);
    return sinks;
  }
  return BuildDefaultSinks();
}

// Resolve per-category level from config, or return default
spdlog::level::level_enum ResolveCategoryLevel(const std::string& name) {
  auto it = g_config.category_levels.find(name);
  if (it != g_config.category_levels.end())
    return it->second;
  return g_config.default_level;
}

// Create a logger and register it
std::shared_ptr<spdlog::logger> CreateCategoryLogger(const std::string& name) {
  auto sinks = BuildCategorySinks(name);
  auto logger = std::make_shared<spdlog::logger>(name, sinks.begin(), sinks.end());
  logger->set_level(ResolveCategoryLevel(name));
  logger->flush_on(g_config.flush_level);
  spdlog::register_logger(logger);
  return logger;
}

}  // namespace

void InitLoggingEarly() {
  std::lock_guard lock(g_mutex);
  if (g_early_initialized || g_initialized)
    return;

#if REX_PLATFORM_WIN32
  auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
#else
  auto sink = std::make_shared<spdlog::sinks::stdout_sink_mt>();
#endif
  sink->set_level(spdlog::level::trace);
  sink->set_pattern("[%l] [%n] %v");
  g_early_sink = sink;

  g_config.default_level = kDefaultLogLevel;

  // Create loggers for any categories already registered during static init
  for (auto& entry : g_registry) {
    if (!entry.name.empty() && !entry.logger)
      entry.logger = CreateCategoryLogger(entry.name);
  }

  // Set default logger to "core" if registered
  for (auto& entry : g_registry) {
    if (entry.name == "core") {
      spdlog::set_default_logger(entry.logger);
      break;
    }
  }
  g_early_initialized = true;
}

void InitLogging(const LogConfig& config) {
  std::lock_guard lock(g_mutex);

  if (g_initialized) {
    g_config = config;
    for (auto& entry : g_registry) {
      if (!entry.logger)
        continue;
      entry.logger->set_level(ResolveCategoryLevel(entry.name));
      entry.logger->flush_on(config.flush_level);
      if (g_config.category_levels.count(entry.name))
        entry.has_explicit_level = true;
    }
    return;
  }

  g_config = config;

  // Early sink handling:
  //   Windows: the early msvc_sink is the persistent debug channel for GUI
  //     apps and does not conflict with the stdout console sink, so keep it.
  //   Non-Windows: drop the early stdout sink unconditionally so file-only
  //     configs don't leak to stdout and console configs don't duplicate.
#if !REX_PLATFORM_WIN32
  if (g_early_sink) {
    for (auto& entry : g_registry) {
      if (entry.logger)
        std::erase(entry.logger->sinks(), g_early_sink);
    }
    g_early_sink.reset();
  }
#endif

  // Console sink (stdout, colored). Intended for console-subsystem processes.
  if (config.log_to_console) {
    auto sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    sink->set_level(spdlog::level::trace);
    sink->set_pattern(config.console_pattern);
    g_console_sink = sink;
  }

  std::filesystem::path resolved_path = config.log_file;
  if (resolved_path.empty() && !config.app_name.empty()) {
    auto log_dir =
        config.log_dir.empty() ? std::filesystem::current_path() / "logs" : config.log_dir;
    if (config.dir_budget_bytes > 0) {
      PruneLogDirectory(log_dir, config.app_name, config.dir_budget_bytes);
    }
    resolved_path = NextSequentialLogPath(log_dir, config.app_name);
  }
  if (!resolved_path.empty()) {
    auto sink = std::make_shared<LogFileSink>(resolved_path, config.file_max_bytes,
                                              config.file_max_count, config.file_header);
    sink->set_level(spdlog::level::trace);
    sink->set_pattern(config.file_pattern);
    g_file_sink = sink;
    g_log_file = sink;
  }

  g_extra_sinks = config.extra_sinks;

  // Rebuild all loggers with new sinks
  for (auto& entry : g_registry) {
    if (entry.name.empty())
      continue;
    if (entry.logger)
      spdlog::drop(entry.name);
    entry.logger = CreateCategoryLogger(entry.name);
    if (g_config.category_levels.count(entry.name))
      entry.has_explicit_level = true;
  }

  // Set default logger to "core"
  for (auto& entry : g_registry) {
    if (entry.name == "core") {
      spdlog::set_default_logger(entry.logger);
      break;
    }
  }
  g_initialized = true;

  if (config.flush_interval.count() > 0)
    spdlog::flush_every(config.flush_interval);
}

void InitLogging(std::filesystem::path log_file, spdlog::level::level_enum level) {
  LogConfig config;
  config.log_file = std::move(log_file);
  config.default_level = level;
  InitLogging(config);
}

void ShutdownLogging() {
  std::lock_guard lock(g_mutex);
  if (!g_initialized && !g_early_initialized)
    return;

  for (auto& entry : g_registry)
    if (entry.logger)
      entry.logger->flush();

  spdlog::shutdown();
  g_registry.clear();
  g_console_sink.reset();
  g_file_sink.reset();
  g_log_file.reset();
  g_early_sink.reset();
  g_extra_sinks.clear();
  g_initialized = false;
  g_early_initialized = false;
}

void FlushLogging() {
  std::lock_guard lock(g_mutex);
  for (auto& entry : g_registry)
    if (entry.logger)
      entry.logger->flush();
}

std::vector<std::filesystem::path> LogFilePaths() {
  std::lock_guard lock(g_mutex);
  return g_log_file ? g_log_file->Paths() : std::vector<std::filesystem::path>{};
}

void ClearLogFile() {
  std::shared_ptr<LogFileSink> file;
  {
    std::lock_guard lock(g_mutex);
    file = g_log_file;
  }
  if (file)
    file->Clear();
}

void SetLogTextFilter(LogTextFilter filter) {
  g_text_filter.store(filter, std::memory_order_release);
}

LogCategoryId RegisterLogCategory(const char* name) {
  std::lock_guard lock(g_mutex);

  // Check for duplicates
  for (size_t i = 0; i < g_registry.size(); ++i) {
    if (g_registry[i].name == name) {
      return LogCategoryId{static_cast<uint16_t>(i)};
    }
  }

  uint16_t id = static_cast<uint16_t>(g_registry.size());
  LogCategoryEntry entry;
  entry.name = name;
  if (g_initialized || g_early_initialized) {
    entry.logger = CreateCategoryLogger(name);
  }
  g_registry.push_back(std::move(entry));
  return LogCategoryId{id};
}

LogCategoryId RegisterLogSubcategory(const char* name, LogCategoryId parent) {
  std::lock_guard lock(g_mutex);

  std::string parent_name;
  if (parent.id < g_registry.size())
    parent_name = g_registry[parent.id].name;
  std::string full_name = parent_name + "." + name;

  for (size_t i = 0; i < g_registry.size(); ++i) {
    if (g_registry[i].name == full_name)
      return LogCategoryId{static_cast<uint16_t>(i)};
  }

  uint16_t id = static_cast<uint16_t>(g_registry.size());
  LogCategoryEntry entry;
  entry.name = full_name;
  entry.parent = parent;
  if (g_initialized || g_early_initialized) {
    entry.logger = CreateCategoryLogger(full_name);
    if (g_config.category_levels.count(full_name))
      entry.has_explicit_level = true;
  }
  g_registry.push_back(std::move(entry));
  return LogCategoryId{id};
}

std::optional<LogCategoryId> FindCategory(const std::string& name) {
  std::lock_guard lock(g_mutex);
  for (size_t i = 0; i < g_registry.size(); ++i) {
    if (g_registry[i].name == name) {
      return LogCategoryId{static_cast<uint16_t>(i)};
    }
  }
  return std::nullopt;
}

std::span<const LogCategoryEntry> GetAllCategories() {
  // No lock: only safe to call from main thread or after init.
  return {g_registry.data(), g_registry.size()};
}

spdlog::logger* GetLoggerRaw(LogCategoryId category) {
  if (!g_initialized && !g_early_initialized)
    InitLoggingEarly();
  if (category.id < g_registry.size()) {
    return g_registry[category.id].logger.get();
  }
  return nullptr;
}

std::shared_ptr<spdlog::logger> GetLogger(LogCategoryId category) {
  if (!g_initialized && !g_early_initialized)
    InitLoggingEarly();
  if (category.id < g_registry.size()) {
    return g_registry[category.id].logger;
  }
  return nullptr;
}

std::shared_ptr<spdlog::logger> GetLogger() {
  return GetLogger(rex::log::core());
}

void SetCategoryLevel(LogCategoryId category, spdlog::level::level_enum level) {
  if (category.id < g_registry.size()) {
    if (auto& logger = g_registry[category.id].logger) {
      logger->set_level(level);
    }
  }
}

void SetAllLevels(spdlog::level::level_enum level) {
  for (auto& entry : g_registry) {
    if (entry.logger)
      entry.logger->set_level(level);
  }
}

void SetRootLevel(LogCategoryId root, spdlog::level::level_enum level) {
  SetCategoryLevel(root, level);
  for (auto& entry : g_registry) {
    if (entry.parent.has_value() && entry.parent->id == root.id && !entry.has_explicit_level &&
        entry.logger)
      entry.logger->set_level(level);
  }
}

void RegisterLogLevelCallback() {
  rex::cvar::RegisterChangeCallback("log_level", [](std::string_view, std::string_view value) {
    if (auto level = ParseLogLevel(std::string(value))) {
      for (size_t i = 0; i < g_registry.size(); ++i) {
        auto& entry = g_registry[i];
        if (!entry.parent.has_value() && entry.logger && !entry.has_explicit_level)
          SetRootLevel(LogCategoryId{static_cast<uint16_t>(i)}, *level);
      }
    }
  });
}

void AddSink(spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  g_extra_sinks.push_back(sink);
  for (auto& entry : g_registry) {
    if (entry.logger)
      entry.logger->sinks().push_back(sink);
  }
}

void AddSink(LogCategoryId category, spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  if (category.id < g_registry.size()) {
    if (auto& logger = g_registry[category.id].logger) {
      logger->sinks().push_back(sink);
    }
  }
}

void RemoveSink(spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  std::erase(g_extra_sinks, sink);
  for (auto& entry : g_registry) {
    if (entry.logger)
      std::erase(entry.logger->sinks(), sink);
  }
}

void RemoveSink(LogCategoryId category, spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  if (category.id < g_registry.size()) {
    if (auto& logger = g_registry[category.id].logger) {
      std::erase(logger->sinks(), sink);
    }
  }
}

void ReplaceConsoleSink(spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  for (auto& entry : g_registry) {
    if (!entry.logger)
      continue;
    auto& sinks = entry.logger->sinks();
    if (g_console_sink)
      std::erase(sinks, g_console_sink);
    if (sink)
      sinks.push_back(sink);
  }
  g_console_sink = sink;
}

void SetConsolePattern(const std::string& pattern) {
  if (g_console_sink)
    g_console_sink->set_pattern(pattern);
}

void SetFilePattern(const std::string& pattern) {
  if (g_file_sink)
    g_file_sink->set_pattern(pattern);
}

// ==========================================================================
// CLI Helpers
// ==========================================================================

std::optional<spdlog::level::level_enum> ParseLogLevel(const std::string& level_str) {
  static const std::unordered_map<std::string, spdlog::level::level_enum> level_map = {
      {"trace", spdlog::level::trace},  {"debug", spdlog::level::debug},
      {"info", spdlog::level::info},    {"warn", spdlog::level::warn},
      {"warning", spdlog::level::warn}, {"error", spdlog::level::err},
      {"err", spdlog::level::err},      {"critical", spdlog::level::critical},
      {"off", spdlog::level::off},
  };

  std::string lower = level_str;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  auto it = level_map.find(lower);
  if (it != level_map.end())
    return it->second;
  return std::nullopt;
}

spdlog::level::level_enum ParseLogLevelOr(const std::string& level_str,
                                          spdlog::level::level_enum default_level) {
  return ParseLogLevel(level_str).value_or(default_level);
}

LogConfig BuildLogConfig(const std::string& cli_level,
                         const std::map<std::string, std::string>& category_levels) {
  LogConfig config;

  // Build-type default
  config.default_level = kDefaultLogLevel;

  // Environment variable
  if (auto env_level = rex::platform::env::get("REX_LOG_LEVEL")) {
    if (auto level = ParseLogLevel(*env_level))
      config.default_level = *level;
  } else if (auto env_level2 = rex::platform::env::get("SPDLOG_LEVEL")) {
    if (auto level = ParseLogLevel(*env_level2))
      config.default_level = *level;
  }

  // CLI global level overrides environment
  if (!cli_level.empty()) {
    if (auto level = ParseLogLevel(cli_level))
      config.default_level = *level;
  }

  // Per-category CLI levels (string-keyed)
  for (const auto& [cat_name, level_str] : category_levels) {
    if (level_str.empty())
      continue;
    if (auto level = ParseLogLevel(level_str)) {
      config.category_levels[cat_name] = *level;
    }
  }

  return config;
}

void ApplyLogCvarOverrides(LogConfig& config) {
  if (rex::cvar::HasNonDefaultValue("log_file")) {
    config.log_file = std::string(REXCVAR_GET(log_file));
  }
  if (rex::cvar::HasNonDefaultValue("log_flush_interval")) {
    config.flush_interval = std::chrono::seconds(REXCVAR_GET(log_flush_interval));
  }
  if (rex::cvar::HasNonDefaultValue("log_max_size_mb")) {
    config.file_max_bytes = uint64_t(REXCVAR_GET(log_max_size_mb)) << 20;
  }
  if (rex::cvar::HasNonDefaultValue("log_max_files")) {
    config.file_max_count = uint32_t(REXCVAR_GET(log_max_files));
  }
}

const LogConfig& LoggingConfig() {
  return g_config;
}

std::map<std::string, std::string> ParseCategoryLevelsFromConfig(
    const std::filesystem::path& config_path) {
  std::map<std::string, std::string> result;
  if (!std::filesystem::exists(config_path))
    return result;

  try {
    auto config = toml::parse_file(config_path.string());
    auto* log_table = config["log"].as_table();
    if (!log_table)
      return result;
    auto* levels_table = (*log_table)["levels"].as_table();
    if (!levels_table)
      return result;

    for (const auto& [key, value] : *levels_table) {
      if (value.is_string())
        result[std::string(key)] = value.as_string()->get();
    }
  } catch (const toml::parse_error&) {}

  return result;
}

}  // namespace rex
