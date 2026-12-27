/**
 * @file        logging/user_path.h
 *
 * @brief       Keeps the player's user name out of log text by replacing their folders.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <rex/module.h>

namespace rex::log {

/**
 * Replaces known folders in a line of text. Either path separator matches either, repeated or not,
 * and a folder is only matched as a whole name, so a longer name that starts the same stays.
 * Nothing is allocated after the folders are added.
 */
class PathRedactor {
 public:
  /**
   * Adds a folder. `lower` and `upper` are the folder in both letter cases, byte for byte; pass the
   * same text twice where case matters. A root or an empty text is ignored.
   */
  void Add(std::string_view lower, std::string_view upper, std::string_view replacement) {
    if (lower.size() != upper.size()) {
      upper = lower;
    }
    Folder folder;
    for (size_t i = 0; i < lower.size(); ++i) {
      const bool separator = IsSeparator(lower[i]);
      // Repeated separators are one, a share's two leading ones included: matching takes them all.
      if (separator && !folder.lower.empty() && folder.lower.back() == '/') {
        continue;
      }
      folder.lower.push_back(separator ? '/' : lower[i]);
      folder.upper.push_back(separator ? '/' : upper[i]);
    }
    while (!folder.lower.empty() && folder.lower.back() == '/') {
      folder.lower.pop_back();
      folder.upper.pop_back();
    }
    if (folder.lower.size() < 2 || (folder.lower.size() == 2 && folder.lower[1] == ':')) {
      return;
    }
    folder.replacement = replacement;
    for (const Folder& known : folders_) {
      if (known.lower == folder.lower && known.upper == folder.upper) {
        return;
      }
    }
    first_[static_cast<unsigned char>(folder.lower[0])] = true;
    first_[static_cast<unsigned char>(folder.upper[0])] = true;
    if (folder.lower[0] == '/') {
      first_[static_cast<unsigned char>('\\')] = true;
    }
    // The longest folder is tried first, so one inside another keeps its own replacement.
    const auto at = std::find_if(folders_.begin(), folders_.end(), [&](const Folder& known) {
      return known.lower.size() < folder.lower.size();
    });
    folders_.insert(at, std::move(folder));
  }

  bool Contains(std::string_view text) const {
    for (size_t i = 0; i < text.size(); ++i) {
      if (first_[static_cast<unsigned char>(text[i])] && Match(text, i).folder) {
        return true;
      }
    }
    return false;
  }

  /** The most bytes Apply can write for a text of this size. */
  size_t Bound(size_t size) const {
    size_t longest = 1;
    for (const Folder& folder : folders_) {
      longest = std::max(longest, folder.replacement.size() / folder.lower.size() + 1);
    }
    return size * longest;
  }

  /** Writes the redacted text to `out`, cut at `capacity`. Returns the bytes written. */
  size_t Apply(std::string_view text, char* out, size_t capacity) const {
    size_t written = 0;
    for (size_t i = 0; i < text.size() && written < capacity;) {
      const Found found = first_[static_cast<unsigned char>(text[i])] ? Match(text, i) : Found{};
      if (!found.folder) {
        out[written++] = text[i++];
        continue;
      }
      for (size_t j = 0; j < found.folder->replacement.size() && written < capacity; ++j) {
        out[written++] = found.folder->replacement[j];
      }
      i += found.length;
    }
    return written;
  }

  /**
   * Redacts a buffer where it stands and returns its new size. A folder whose replacement is longer
   * than the text it matched is left alone, so this is for short replacements such as "~".
   */
  size_t ApplyInPlace(char* text, size_t size) const {
    size_t written = 0;
    for (size_t i = 0; i < size;) {
      const Found found = first_[static_cast<unsigned char>(text[i])]
                              ? Match(std::string_view(text, size), i)
                              : Found{};
      if (!found.folder || found.folder->replacement.size() > found.length) {
        text[written++] = text[i++];
        continue;
      }
      for (const char c : found.folder->replacement) {
        text[written++] = c;
      }
      i += found.length;
    }
    return written;
  }

 private:
  struct Folder {
    std::string lower;
    std::string upper;
    std::string replacement;
  };
  struct Found {
    const Folder* folder = nullptr;
    size_t length = 0;
  };

  static bool IsSeparator(char c) { return c == '/' || c == '\\'; }

  static bool EndsName(std::string_view text, size_t at) {
    if (at >= text.size()) {
      return true;
    }
    constexpr std::string_view kEnds{"/\\ \t\r\n\"'`,;:()[]{}<>|*?=&\0", 24};
    if (kEnds.find(text[at]) != std::string_view::npos) {
      return true;
    }
    // A full stop ends a sentence only when nothing of a name follows it.
    constexpr std::string_view kAfterStop{" \r\n\"'"};
    return text[at] == '.' &&
           (at + 1 >= text.size() || kAfterStop.find(text[at + 1]) != std::string_view::npos);
  }

  Found Match(std::string_view text, size_t start) const {
    for (const Folder& folder : folders_) {
      size_t at = start;
      size_t i = 0;
      for (; i < folder.lower.size() && at < text.size(); ++i) {
        if (folder.lower[i] == '/') {
          if (!IsSeparator(text[at])) {
            break;
          }
          while (at < text.size() && IsSeparator(text[at])) {
            ++at;
          }
        } else if (text[at] == folder.lower[i] || text[at] == folder.upper[i]) {
          ++at;
        } else {
          break;
        }
      }
      if (i == folder.lower.size() && EndsName(text, at)) {
        return {&folder, at - start};
      }
    }
    return {};
  }

  std::vector<Folder> folders_;
  std::array<bool, 256> first_{};
};

/**
 * The redactor for this user's folders, built on the first call. The logger applies it to every
 * line; code that writes a log file itself applies it too. Do not call it first from a signal or
 * crash handler.
 */
REX_API const PathRedactor& UserPathRedactor();

/** UserPathRedactor once it is built, else null. Safe in a signal or crash handler. */
REX_API const PathRedactor* UserPathRedactorIfBuilt();

}  // namespace rex::log
