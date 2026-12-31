/**
 * @file        base/capped_file_sink.h
 * @brief       The log file sink behind log.session_budget
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string_view>
#include <system_error>

#include <spdlog/details/file_helper.h>
#include <spdlog/details/log_msg.h>
#include <spdlog/sinks/base_sink.h>

namespace rex::log {

/** The file with the newest lines, and the one before it, of the log at `path`. */
inline std::filesystem::path TailLogFile(std::filesystem::path path) {
  return path.replace_extension(".tail");
}

inline std::filesystem::path OldTailLogFile(std::filesystem::path path) {
  return path.replace_extension(".tail-old");
}

/**
 * Keeps the start and the end of a session within a byte budget.
 *
 * The log file takes lines until half the budget is used. Later lines go to the tail file, and
 * when that holds a quarter of the budget it becomes the old tail file and a new one starts, so
 * the newest quarter of a budget, at least, is always on disk. Errors and the crash category are
 * also written to the log file itself, within a reserve of 1,000,000 bytes.
 *
 * POSIX crash reporters can append to the log file outside this sink. From their code, not a
 * measurement: LARecomp's Linux reporter emits at most 67 records of 1,152 bytes (77,184 bytes),
 * and the SDK reporter at most 96 records of 513 bytes (49,248 bytes).
 */
class CappedFileSink final : public spdlog::sinks::base_sink<std::mutex> {
 public:
  CappedFileSink(const std::filesystem::path& path, uint64_t budget)
      : path_(path),
        segment_(budget / 4),
        head_budget_(budget - 2 * (budget / 4)),
        limit_(head_budget_ + 1000000) {
    file_.open(path.native(), false);
    written_ = file_.size();
    std::error_code ec;
    std::filesystem::remove(TailLogFile(path_), ec);
    std::filesystem::remove(OldTailLogFile(path_), ec);
  }

 protected:
  void sink_it_(const spdlog::details::log_msg& message) override {
    const bool emergency =
        message.level >= spdlog::level::err || message.logger_name == "larecomp_crash";
    spdlog::memory_buf_t line;
    formatter_->format(message, line);
    if (!full_ && !emergency && (written_ >= head_budget_ || line.size() > head_budget_ - written_)) {
      Notice();
    }
    const bool after_head = full_;
    if (emergency) {
      const uint64_t limit = limit_ - (full_ ? 0 : kNotice.size());
      if (written_ <= limit && line.size() <= limit - written_) {
        file_.write(line);
        written_ += line.size();
        if (written_ >= head_budget_) Notice();
      }
    } else if (!full_) {
      file_.write(line);
      written_ += line.size();
      if (written_ >= head_budget_) Notice();
    }
    // The line that filled the log file is in it already.
    if (after_head) WriteTail(line);
  }

  void flush_() override {
    file_.flush();
    if (tail_) tail_->flush();
  }

 private:
  void WriteTail(const spdlog::memory_buf_t& line) {
    if (line.size() > segment_) return;
    if (tail_ && tail_written_ + line.size() > segment_) {
      tail_.reset();
      std::error_code ec;
      std::filesystem::rename(TailLogFile(path_), OldTailLogFile(path_), ec);
      // A tail that cannot be moved aside is started over, which still keeps the budget.
    }
    if (!tail_) {
      auto opened = std::make_unique<spdlog::details::file_helper>();
      opened->open(TailLogFile(path_).native(), true);
      tail_ = std::move(opened);
      tail_written_ = 0;
    }
    tail_->write(line);
    tail_written_ += line.size();
  }

  void Notice() {
    if (full_) return;
    full_ = true;
    if (written_ > limit_ || kNotice.size() > limit_ - written_) return;
    spdlog::memory_buf_t line;
    line.append(kNotice.data(), kNotice.data() + kNotice.size());
    file_.write(line);
    written_ += line.size();
  }

  static constexpr std::string_view kNotice =
      "Log file size limit reached; the newest lines are now in the .tail and .tail-old files.\n";
  std::filesystem::path path_;
  spdlog::details::file_helper file_;
  std::unique_ptr<spdlog::details::file_helper> tail_;
  uint64_t segment_;
  uint64_t head_budget_;
  uint64_t limit_;
  uint64_t written_ = 0;
  uint64_t tail_written_ = 0;
  bool full_ = false;
};

}  // namespace rex::log
