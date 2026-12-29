#include <algorithm>
#include <charconv>
#include <chrono>
#include <format>
#include <limits>
#include <map>
#include <sstream>
#include <thread>

#include <toml++/toml.hpp>

#include <rex/hash.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/string/text.h>

#include "base/platform/host_file_sync.h"
#include "base/settings/settings_internal.h"
#include "base/utf8_codec.h"

namespace rex {

namespace {

constexpr std::string_view kConfigFileSetting = "app.config_file";

std::vector<std::string_view> SplitName(std::string_view name) {
  std::vector<std::string_view> parts;
  size_t start = 0;
  while (start <= name.size()) {
    const size_t dot = name.find('.', start);
    parts.push_back(name.substr(start, dot == std::string_view::npos ? dot : dot - start));
    if (dot == std::string_view::npos) {
      break;
    }
    start = dot + 1;
  }
  return parts;
}

Result<toml::table*> TableFor(toml::table& root, std::string_view name) {
  const std::vector<std::string_view> parts = SplitName(name);
  toml::table* table = &root;
  std::string joined;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    joined += joined.empty() ? std::string(parts[i]) : "." + std::string(parts[i]);
    const std::string part(parts[i]);
    toml::node* child = table->get(part);
    if (!child) {
      table->insert_or_assign(part, toml::table());
      child = table->get(part);
    }
    table = child->as_table();
    if (!table) {
      return Err<toml::table*>(ErrorCategory::kConfig,
                               std::format("cannot save {}, {} is a value", name, joined));
    }
  }
  return table;
}

void RemoveEntry(toml::table& root, std::string_view name) {
  const std::vector<std::string_view> parts = SplitName(name);
  std::vector<std::pair<toml::table*, std::string>> path;
  toml::table* table = &root;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    path.emplace_back(table, std::string(parts[i]));
    table = table->get_as<toml::table>(parts[i]);
    if (!table) {
      return;
    }
  }
  if (!table->erase(parts.back())) {
    return;
  }
  for (size_t i = path.size(); i > 0; --i) {
    toml::table* child = path[i - 1].first->get_as<toml::table>(path[i - 1].second);
    if (!child || !child->empty()) {
      break;
    }
    path[i - 1].first->erase(path[i - 1].second);
  }
}

template <typename T>
bool ParseNumber(const std::string& text, T& out) {
  const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), out);
  return ec == std::errc() && end == text.data() + text.size();
}

Result<void> InsertValue(toml::table& table, const SettingBase& setting, const std::string& text) {
  const std::string key(SplitName(setting.GetName()).back());
  const auto invalid = [&] {
    return Err(ErrorCategory::kConfig,
               std::format("cannot save {}, '{}' is not a number", setting.GetName(), text));
  };
  switch (setting.GetType()) {
    case SettingType::kBool:
      table.insert_or_assign(key, text == "true");
      break;
    case SettingType::kI32:
    case SettingType::kI64: {
      i64 value = 0;
      if (!ParseNumber(text, value)) {
        return invalid();
      }
      table.insert_or_assign(key, static_cast<int64_t>(value));
      break;
    }
    case SettingType::kU32:
    case SettingType::kU64: {
      u64 value = 0;
      if (!ParseNumber(text, value)) {
        return invalid();
      }
      if (value > static_cast<u64>(std::numeric_limits<int64_t>::max())) {
        table.insert_or_assign(key, text);
      } else {
        table.insert_or_assign(key, static_cast<int64_t>(value));
      }
      break;
    }
    case SettingType::kF64: {
      f64 value = 0;
      if (!detail::ParseSetting(text, value)) {
        return invalid();
      }
      table.insert_or_assign(key, value);
      break;
    }
    default:
      table.insert_or_assign(key, text);
      break;
  }
  return Ok();
}

std::string DescribeParseError(const std::filesystem::path& file, const toml::parse_error& error) {
  return std::format("{}: {} (line {}, column {})", string::PathToUTF8(file),
                     std::string(error.description()), error.source().begin.line,
                     error.source().begin.column);
}

Result<toml::table> ParseExisting(const std::filesystem::path& file) {
  std::error_code ec;
  if (!std::filesystem::exists(file, ec) && !ec) {
    return toml::table();
  }
  auto bytes = platform::ReadHostFile(file);
  if (!bytes) {
    return std::unexpected(bytes.error());
  }
  const std::string text(bytes->begin(), bytes->end());
  try {
    auto table = toml::parse(text, string::PathToUTF8(file));
    auto snapshot = text;
    const auto recovery = GetSettingsRegistry().RecoverConfig(file, snapshot);
    if (recovery.line && recovery.copy.empty())
      return Err<toml::table>(ErrorCategory::kConfig, "cannot back up settings before save");
    return table;
  } catch (const toml::parse_error& error) {
    return Err<toml::table>(ErrorCategory::kConfig, DescribeParseError(file, error));
  }
}

Result<platform::InstanceLock> LockConfigFile(const std::filesystem::path& file) {
  std::error_code ec;
  std::filesystem::path absolute = std::filesystem::absolute(file, ec);
  if (ec) {
    absolute = file;
  }
  const std::string name =
      std::format("settings-{}", HashBytes(string::PathToUTF8(absolute.lexically_normal())));
  constexpr u32 kAttempts = 100;
  for (u32 attempt = 1;; ++attempt) {
    auto lock = platform::InstanceLock::Acquire(name);
    if (lock || attempt == kAttempts) {
      return lock;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

void CollectLeaves(const toml::table& table, const std::string& prefix,
                   const std::filesystem::path& file,
                   std::vector<std::pair<std::string, std::string>>& out,
                   std::vector<std::string>& notices) {
  for (auto&& [key, node] : table) {
    std::string name =
        prefix.empty() ? std::string(key.str()) : prefix + "." + std::string(key.str());
    if (auto* child = node.as_table()) {
      CollectLeaves(*child, name, file, out, notices);
    } else if (node.is_array()) {
      notices.push_back(std::format("{}: key '{}' is an array, so it is ignored",
                                    string::PathToUTF8(file), name));
    } else if (node.is_date() || node.is_time() || node.is_date_time()) {
      notices.push_back(std::format("{}: key '{}' is a date or time, so it is ignored",
                                    string::PathToUTF8(file), name));
    } else if (auto* b = node.as_boolean()) {
      out.emplace_back(name, b->get() ? "true" : "false");
    } else if (auto* i = node.as_integer()) {
      out.emplace_back(name, std::to_string(i->get()));
    } else if (auto* f = node.as_floating_point()) {
      out.emplace_back(name, detail::RenderSetting(f->get()));
    } else if (auto* s = node.as_string()) {
      out.emplace_back(name, s->get());
    }
  }
}

// The sequence number orders copies even on filesystems with coarse timestamps.
// Serialize the scan and the durable write across concurrent starts.
std::filesystem::path KeepCopy(const std::filesystem::path& file, std::string_view bytes) {
  namespace fs = std::filesystem;
  auto lock_path = file;
  auto lock = LockConfigFile(lock_path += ".unreadable");
  if (!lock)
    return {};
  const auto prefix = string::PathToUTF8(file.filename()) + ".unreadable-";
  std::map<u64, fs::path> copies;
  std::error_code ec;
  const auto dir = file.has_parent_path() ? file.parent_path() : fs::path(".");
  for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    auto name = string::PathToUTF8(it->path().filename());
    u64 n;
    if (name.starts_with(prefix) && ParseNumber(name.substr(prefix.size()), n) && n &&
        name == prefix + std::to_string(n)) {
      if (!fs::is_regular_file(it->symlink_status(ec)))
        return {};
      copies.emplace(n, it->path());
    }
  }
  if (ec)
    return {};
  for (const auto& [n, path] : copies) {
    const auto size = fs::file_size(path, ec);
    if (ec)
      return {};
    if (size != bytes.size())
      continue;
    auto old = platform::ReadHostFile(path);
    if (!old)
      return {};
    if (std::string(old->begin(), old->end()) == bytes)
      return path;
  }
  const u64 next = copies.empty() ? 1 : copies.rbegin()->first + 1;
  auto path = file;
  path += ".unreadable-" + std::to_string(next);
  if (!next || !platform::detail::WriteHostFileToDisk(path, bytes))
    return {};
  while (copies.size() >= 5) {
    if (!fs::remove(copies.begin()->second, ec)) {
      fs::remove(path, ec);
      return {};
    }
    copies.erase(copies.begin());
  }
  return path;
}

}  // namespace

ConfigRecovery SettingsRegistry::RecoverConfig(const std::filesystem::path& file,
                                               std::string& text) const {
  ConfigRecovery report;
  const std::string original = text;
  const auto note = [&](size_t line, std::string why) {
    if (!report.line || line < report.line)
      report.line = line;
    report.details += std::format("line {} skipped: {}. ", line, why);
  };
  // Keep line numbers stable for subsequent errors and for the title's own parser.
  std::vector<size_t> starts{0};
  for (size_t i = 0; i < text.size(); ++i)
    if (text[i] == '\n' && i + 1 < text.size())
      starts.push_back(i + 1);
  const auto line_at = [&](size_t i) {
    auto line = std::string_view(text).substr(starts[i], text.find('\n', starts[i]) - starts[i]);
    if (line.starts_with("\xef\xbb\xbf"))
      line.remove_prefix(3);
    return line.substr(std::min(line.size(), line.find_first_not_of(" \t\r")));
  };
  const auto blank = [&](size_t i) {
    const auto end = i + 1 < starts.size() ? starts[i + 1] : text.size();
    for (size_t j = starts[i]; j < end; ++j)
      if (text[j] != '\n' && !(text[j] == '\r' && j + 1 < end && text[j + 1] == '\n'))
        text[j] = ' ';
  };
  // The UTF-8 reader can report the previous code point for a bad byte.
  // Replace the bad line with a syntax error at its own position instead.
  for (size_t i = 0; i < starts.size(); ++i) {
    auto line = line_at(i);
    const char* p = line.data();
    const char* end = p + line.size();
    while (p < end) {
      if (!*p || string::IsInvalidByte(string::DecodeUTF8(p, end))) {
        const bool header = line.starts_with('[');
        blank(i);
        text[starts[i]] = header ? '[' : '!';
        note(i + 1, "invalid UTF-8 or NUL");
        break;
      }
    }
  }
  if (starts.size() == 1 && line_at(0).empty())
    note(1, "empty settings file");
  for (unsigned attempt = 0;; ++attempt) {
    try {
      auto root = toml::parse(text);
      bool reformat = false;
      std::lock_guard lock(state_->mutex);
      const auto inspect = [&](auto&& self, toml::table& table, std::string prefix) -> void {
        std::vector<std::string> rejected;
        for (auto&& [key, node] : table) {
          auto name = prefix + std::string(key.str());
          auto setting = state_->settings.find(name);
          if (setting == state_->settings.end()) {
            auto alias = state_->aliases.find(name);
            if (alias != state_->aliases.end())
              setting = state_->settings.find(alias->second);
          }
          if (setting == state_->settings.end()) {
            if (auto* child = node.as_table())
              self(self, *child, name + ".");
            continue;
          }
          const auto type = setting->second->GetType();
          // Older files quote numbers and switches. Keep accepted spellings, including
          // unsigned values too large for a TOML integer.
          const bool valid =
              node.is_string()    ? type == SettingType::kString ||
                                        bool(setting->second->Check(node.as_string()->get()))
              : node.is_boolean() ? type == SettingType::kBool
              : node.is_integer() ? type != SettingType::kBool && type != SettingType::kString &&
                                        type != SettingType::kPath
                                  : node.is_floating_point() && type == SettingType::kF64;
          if (!valid) {
            note(node.source().begin.line,
                 name + (node.is_date() || node.is_time() || node.is_date_time()
                             ? " is a date or time"
                             : " has the wrong value type"));
            // A bad field inside an inline table shares a line with valid
            // siblings. Only in this case regenerate the in-memory TOML.
            rejected.emplace_back(key.str());
            if (node.is_table() || table.is_inline()) {
              reformat = true;
            } else {
              for (size_t i = node.source().begin.line; i <= node.source().end.line; ++i)
                blank(i - 1);
            }
          }
        }
        for (const auto& key : rejected)
          table.erase(key);
      };
      inspect(inspect, root, {});
      if (reformat) {
        std::ostringstream cleaned;
        cleaned << root;
        text = cleaned.str();
      }
      break;
    } catch (const toml::parse_error& error) {
      report.syntax_error = true;
      size_t i = std::clamp<size_t>(error.source().begin.line, 1, starts.size()) - 1;
      // A cut-off array may first fail on the next perfectly good key. Walk
      // back to a complete prefix, charging those parses to the same limit.
      while (i && attempt < 32) {
        try {
          ++attempt;
          (void)toml::parse(std::string_view(text).substr(0, starts[i]));
          break;
        } catch (const toml::parse_error&) {
          --i;
        }
      }
      while (i && line_at(i).empty())
        --i;
      note(i + 1, DescribeParseError(file, error));
      if (attempt >= 32 || line_at(i).empty()) {
        report.details += "Recovery stopped. ";
        text.clear();
        break;
      }
      const bool header = line_at(i).starts_with('[');
      blank(i++);
      if (header)
        while (i < starts.size() && !line_at(i).starts_with('['))
          blank(i++);
    }
  }
  if (report.line)
    report.copy = KeepCopy(file, original);
  return report;
}

Result<void> SettingsRegistry::Save(const std::filesystem::path& file) const {
  auto lock = LockConfigFile(file);
  if (!lock) {
    return std::unexpected(lock.error());
  }
  auto parsed = ParseExisting(file);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  toml::table root = std::move(*parsed);
  {
    std::lock_guard registry_lock(state_->mutex);
    for (auto& [name, setting] : state_->settings) {
      const SettingEntry entry = setting->GetEntry();
      if (setting->GetConstraints().no_save) {
        RemoveEntry(root, name);
        continue;
      }
      switch (entry.layer) {
        case SettingLayer::kFile:
        case SettingLayer::kRuntime: {
          auto table = TableFor(root, name);
          if (!table) {
            return std::unexpected(table.error());
          }
          REX_TRY_VOID(InsertValue(**table, *setting, entry.text));
          break;
        }
        case SettingLayer::kDefault:
        case SettingLayer::kTitle:
          RemoveEntry(root, name);
          break;
        default:
          break;
      }
    }
  }
  std::ostringstream text;
  text << root << "\n";
  return platform::detail::WriteHostFileToDisk(file, text.str());
}

Result<void> SettingsRegistry::Load(const std::filesystem::path& file, SettingLayer layer) {
  toml::table parsed;
  std::string parse_failure;
  try {
    auto bytes = platform::ReadHostFile(file);
    if (!bytes)
      return std::unexpected(bytes.error());
    std::string text(bytes->begin(), bytes->end());
    auto recovery = RecoverConfig(file, text);
    parsed = toml::parse(text);
    if (recovery.line) {
      auto message = string::PathToUTF8(file) + ": " + recovery.details +
                     (recovery.copy.empty() ? "Could not keep a copy."
                                            : "Copy kept at " + string::PathToUTF8(recovery.copy));
      state_->AddNotice(message);
      if (recovery.syntax_error)
        parse_failure = std::move(message);
    }
  } catch (const toml::parse_error& error) {
    return Err(ErrorCategory::kConfig, DescribeParseError(file, error));
  }
  std::vector<std::pair<std::string, std::string>> leaves;
  std::vector<std::string> notices;
  CollectLeaves(parsed, {}, file, leaves, notices);
  for (std::string& notice : notices) {
    state_->AddNotice(std::move(notice));
  }
  if (leaves.empty() && !parse_failure.empty())
    return Err(ErrorCategory::kConfig, parse_failure);
  const SettingsBatch batch;
  const auto resolve_alias = [this](const std::string& name) {
    std::lock_guard lock(state_->mutex);
    const auto alias = state_->aliases.find(name);
    return alias != state_->aliases.end() && !state_->settings.contains(name) ? alias->second
                                                                              : name;
  };
  for (auto& [name, text] : leaves) {
    if (resolve_alias(name) == kConfigFileSetting) {
      state_->AddNotice(std::format("{}: {} cannot be set from the config file, so it is ignored",
                                    string::PathToUTF8(file), kConfigFileSetting));
      continue;
    }
    if (auto r = SetText(layer, name, text); !r) {
      state_->AddNotice(std::format("{}: {}, so it is ignored", string::PathToUTF8(file),
                                    r.error().GetDescription()));
    }
  }
  return Ok();
}

}  // namespace rex
