/**
 * @file        tests/unit/filesystem/host_move_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "rex_test.h"

#include <cerrno>
#include <string>

#include "filesystem/host_move_no_replace.h"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>
#endif

namespace {

using rex::filesystem::HostMoveOps;
using rex::filesystem::MoveHostPath;

struct FakeOps {
  int exclusive_error = 0;
  int destination_error = 0;
  int rename_error = 0;
  int exclusive_calls = 0;
  int destination_calls = 0;
  int rename_calls = 0;
  std::string checked_path;
  std::string rename_from;
  std::string rename_to;

  static FakeOps* Self(void* context) { return static_cast<FakeOps*>(context); }

  static int Exclusive(void* context, const char*, const char*) {
    FakeOps& ops = *Self(context);
    ++ops.exclusive_calls;
    return ops.exclusive_error;
  }

  static int Destination(void* context, const char* path) {
    FakeOps& ops = *Self(context);
    ++ops.destination_calls;
    ops.checked_path = path;
    return ops.destination_error;
  }

  static int Rename(void* context, const char* from, const char* to) {
    FakeOps& ops = *Self(context);
    ++ops.rename_calls;
    ops.rename_from = from;
    ops.rename_to = to;
    return ops.rename_error;
  }

  HostMoveOps Ops() { return {&Exclusive, &Destination, &Rename, this}; }

  int Run(bool replace_existing, const char* from = "old-file", const char* to = "new-file") {
    return MoveHostPath(from, to, replace_existing, Ops());
  }
};

}  // namespace

REX_TEST_CASE("host move: a free destination uses the exclusive move when there is one",
              "[filesystem][host]") {
  FakeOps ops;
  CHECK(ops.Run(false) == 0);
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: a taken destination with no replace stops at the exclusive move",
              "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = EEXIST;
  CHECK(ops.Run(false) == EEXIST);
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: without an exclusive move a free destination is checked and renamed",
              "[filesystem][host]") {
  for (const char* from : {"old-file", "old-folder"}) {
    for (const char* to : {"new-file", "new-folder"}) {
      FakeOps ops;
      ops.exclusive_error = ENOSYS;
      CHECK(ops.Run(false, from, to) == 0);
      CHECK(ops.exclusive_calls == 1);
      CHECK(ops.destination_calls == 1);
      CHECK(ops.rename_calls == 1);
      CHECK(ops.checked_path == to);
      CHECK(ops.rename_from == from);
      CHECK(ops.rename_to == to);
    }
  }
}

REX_TEST_CASE("host move: without an exclusive move a taken destination is never renamed",
              "[filesystem][host]") {
  for (const char* from : {"old-file", "old-folder"}) {
    for (const char* to : {"new-file", "new-folder"}) {
      FakeOps ops;
      ops.exclusive_error = ENOSYS;
      ops.destination_error = EEXIST;
      CHECK(ops.Run(false, from, to) == EEXIST);
      CHECK(ops.exclusive_calls == 1);
      CHECK(ops.destination_calls == 1);
      CHECK(ops.rename_calls == 0);
    }
  }
}

REX_TEST_CASE("host move: a replacement is a plain rename for a free or taken destination",
              "[filesystem][host]") {
  for (const bool exclusive_available : {true, false}) {
    for (const bool taken : {false, true}) {
      for (const char* from : {"old-file", "old-folder"}) {
        for (const char* to : {"new-file", "new-folder"}) {
          FakeOps ops;
          ops.exclusive_error = exclusive_available ? (taken ? EEXIST : 0) : ENOSYS;
          ops.destination_error = taken ? EEXIST : 0;
          CHECK(ops.Run(true, from, to) == 0);
          CHECK(ops.exclusive_calls == 0);
          CHECK(ops.destination_calls == 0);
          CHECK(ops.rename_calls == 1);
          CHECK(ops.rename_from == from);
          CHECK(ops.rename_to == to);
        }
      }
    }
  }
}

REX_TEST_CASE("host move: other exclusive move errors are not retried", "[filesystem][host]") {
  for (const int error : {EACCES, EXDEV, EIO, EROFS}) {
    FakeOps ops;
    ops.exclusive_error = error;
    CHECK(ops.Run(false) == error);
    CHECK(ops.exclusive_calls == 1);
    CHECK(ops.destination_calls == 0);
    CHECK(ops.rename_calls == 0);
  }
}

REX_TEST_CASE("host move: a destination check failure stops before renaming", "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = ENOSYS;
  ops.destination_error = EACCES;
  CHECK(ops.Run(false) == EACCES);
  CHECK(ops.destination_calls == 1);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: rename errors are reported for both policies", "[filesystem][host]") {
  for (const int error : {EACCES, EROFS, ENOTEMPTY, EXDEV}) {
    for (const bool replace_existing : {false, true}) {
      FakeOps ops;
      ops.exclusive_error = ENOSYS;
      ops.rename_error = error;
      CHECK(ops.Run(replace_existing) == error);
      CHECK(ops.rename_calls == 1);
    }
  }
}

#if !defined(_WIN32)
namespace {

struct RealOps {
  bool exclusive_available = true;

  static int Exclusive(void* context, const char* from, const char* to) {
    if (!static_cast<RealOps*>(context)->exclusive_available) {
      return ENOSYS;
    }
#if defined(__linux__)
    return renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0 ? 0 : errno;
#else
    (void)from;
    (void)to;
    return ENOSYS;
#endif
  }

  static int Destination(void*, const char* path) {
    struct stat st {};
    if (lstat(path, &st) == 0) {
      return EEXIST;
    }
    return errno == ENOENT ? 0 : errno;
  }

  static int Rename(void*, const char* from, const char* to) {
    return rename(from, to) == 0 ? 0 : errno;
  }

  int Run(const std::filesystem::path& from, const std::filesystem::path& to,
          bool replace_existing) {
    const HostMoveOps kOps{&Exclusive, &Destination, &Rename, this};
    return MoveHostPath(from.c_str(), to.c_str(), replace_existing, kOps);
  }
};

void WriteFile(const std::filesystem::path& path, std::string_view text) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), {});
}

std::filesystem::path FreshFolder(const char* name) {
  const std::filesystem::path folder =
      std::filesystem::temp_directory_path() / "rex_host_move_test" / name;
  std::filesystem::remove_all(folder);
  std::filesystem::create_directories(folder);
  return folder;
}

}  // namespace

REX_TEST_CASE("host move: on POSIX files and folders move under every policy and mode",
              "[filesystem][host]") {
  for (const bool exclusive_available : {true, false}) {
    for (const bool replace_existing : {false, true}) {
      // A file to a free name.
      {
        const auto folder = FreshFolder("file_free");
        const auto from = folder / "old.bin";
        const auto to = folder / "new.bin";
        WriteFile(from, "save");
        RealOps ops;
        ops.exclusive_available = exclusive_available;
        CHECK(ops.Run(from, to, replace_existing) == 0);
        CHECK_FALSE(std::filesystem::exists(from));
        CHECK(ReadFile(to) == "save");
        std::filesystem::remove_all(folder);
      }
      // A folder to a free name.
      {
        const auto folder = FreshFolder("folder_free");
        const auto from = folder / "old";
        const auto to = folder / "new";
        std::filesystem::create_directories(from);
        WriteFile(from / "file.bin", "contents");
        RealOps ops;
        ops.exclusive_available = exclusive_available;
        CHECK(ops.Run(from, to, replace_existing) == 0);
        CHECK_FALSE(std::filesystem::exists(from));
        CHECK(ReadFile(to / "file.bin") == "contents");
        std::filesystem::remove_all(folder);
      }
      // A file onto a taken name.
      {
        const auto folder = FreshFolder("file_taken");
        const auto from = folder / "old.bin";
        const auto to = folder / "new.bin";
        WriteFile(from, "save");
        WriteFile(to, "existing");
        RealOps ops;
        ops.exclusive_available = exclusive_available;
        if (replace_existing) {
          CHECK(ops.Run(from, to, true) == 0);
          CHECK_FALSE(std::filesystem::exists(from));
          CHECK(ReadFile(to) == "save");
        } else {
          CHECK(ops.Run(from, to, false) == EEXIST);
          CHECK(ReadFile(from) == "save");
          CHECK(ReadFile(to) == "existing");
        }
        std::filesystem::remove_all(folder);
      }
      // A folder onto a taken name (an empty folder for replacement).
      {
        const auto folder = FreshFolder("folder_taken");
        const auto from = folder / "old";
        const auto to = folder / "new";
        std::filesystem::create_directories(from);
        std::filesystem::create_directories(to);
        WriteFile(from / "file.bin", "contents");
        RealOps ops;
        ops.exclusive_available = exclusive_available;
        if (replace_existing) {
#if defined(__linux__)
          CHECK(ops.Run(from, to, true) == 0);
          CHECK_FALSE(std::filesystem::exists(from));
          CHECK(ReadFile(to / "file.bin") == "contents");
#else
          const int error = ops.Run(from, to, true);
          CHECK(error != 0);
          CHECK(ReadFile(from / "file.bin") == "contents");
#endif
        } else {
          CHECK(ops.Run(from, to, false) == EEXIST);
          CHECK(ReadFile(from / "file.bin") == "contents");
        }
        std::filesystem::remove_all(folder);
      }
    }
  }
}

REX_TEST_CASE("host move: on POSIX a missing source is reported before a rename",
              "[filesystem][host]") {
  const auto folder = FreshFolder("missing");
  RealOps ops;
  ops.exclusive_available = false;
  CHECK(ops.Run(folder / "absent.bin", folder / "new.bin", false) == ENOENT);
  CHECK_FALSE(std::filesystem::exists(folder / "new.bin"));
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX a replacement replaces a target that appeared",
              "[filesystem][host]") {
  const auto folder = FreshFolder("replace_appeared");
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");
  WriteFile(to, "other writer");
  RealOps ops;
  ops.exclusive_available = false;
  CHECK(ops.Run(from, to, true) == 0);
  CHECK_FALSE(std::filesystem::exists(from));
  CHECK(ReadFile(to) == "save");
  std::filesystem::remove_all(folder);
}
#endif
