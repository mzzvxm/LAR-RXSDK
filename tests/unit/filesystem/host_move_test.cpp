/**
 * @file        tests/unit/filesystem/host_move_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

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

using rex::filesystem::MoveNoReplace;
using rex::filesystem::NoReplaceMoveOps;

struct FakeOps {
  int native_error = ENOSYS;
  int stat_error = 0;
  bool directory = false;
  int link_error = 0;
  int unlink_error = 0;
  int native_calls = 0;
  int stat_calls = 0;
  int link_calls = 0;
  int unlink_calls = 0;
  std::string last_link_from;
  std::string last_link_to;
  std::string last_unlink;

  static FakeOps* Self(void* context) { return static_cast<FakeOps*>(context); }

  static int Native(void* context, const char*, const char*) {
    FakeOps& ops = *Self(context);
    ++ops.native_calls;
    return ops.native_error;
  }

  static int Stat(void* context, const char*, bool* is_directory) {
    FakeOps& ops = *Self(context);
    ++ops.stat_calls;
    *is_directory = ops.directory;
    return ops.stat_error;
  }

  static int Link(void* context, const char* from, const char* to) {
    FakeOps& ops = *Self(context);
    ++ops.link_calls;
    ops.last_link_from = from;
    ops.last_link_to = to;
    return ops.link_error;
  }

  static int Unlink(void* context, const char* path) {
    FakeOps& ops = *Self(context);
    ++ops.unlink_calls;
    ops.last_unlink = path;
    return ops.unlink_error;
  }

  int Run() {
    const NoReplaceMoveOps kOps{&Native, &Stat, &Link, &Unlink, this};
    return MoveNoReplace("save.tmp", "save.bin", kOps);
  }
};

}  // namespace

REX_TEST_CASE("host move: the exclusive move does the whole move", "[filesystem][host]") {
  FakeOps ops;
  ops.native_error = 0;
  CHECK(ops.Run() == 0);
  CHECK(ops.native_calls == 1);
  CHECK(ops.stat_calls == 0);
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
}

REX_TEST_CASE("host move: an existing destination is never replaced", "[filesystem][host]") {
  FakeOps ops;
  ops.native_error = EEXIST;
  CHECK(ops.Run() == EEXIST);
  CHECK(ops.native_calls == 1);
  CHECK(ops.stat_calls == 0);
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
}

REX_TEST_CASE("host move: without an exclusive move a file uses a hard link", "[filesystem][host]") {
  FakeOps ops;
  ops.native_error = ENOSYS;
  CHECK(ops.Run() == 0);
  CHECK(ops.native_calls == 1);
  CHECK(ops.stat_calls == 1);
  CHECK(ops.link_calls == 1);
  CHECK(ops.unlink_calls == 1);
  CHECK(ops.last_link_from == "save.tmp");
  CHECK(ops.last_link_to == "save.bin");
  CHECK(ops.last_unlink == "save.tmp");
}

REX_TEST_CASE("host move: without an exclusive move a folder is refused", "[filesystem][host]") {
  FakeOps ops;
  ops.native_error = ENOSYS;
  ops.directory = true;
  CHECK(ops.Run() == ENOTSUP);
  CHECK(ops.native_calls == 1);
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
}

REX_TEST_CASE("host move: without hard links the move fails closed", "[filesystem][host]") {
  for (const int error : {EPERM, EMLINK, ENOSYS, EINVAL, ENOTSUP}) {
    FakeOps ops;
    ops.native_error = ENOSYS;
    ops.link_error = error;
    CHECK(ops.Run() == ENOTSUP);
    CHECK(ops.link_calls == 1);
    CHECK(ops.unlink_calls == 0);
  }
}

REX_TEST_CASE("host move: other link errors are reported unchanged", "[filesystem][host]") {
  for (const int error : {EEXIST, EACCES, EXDEV, EIO}) {
    FakeOps ops;
    ops.native_error = ENOSYS;
    ops.link_error = error;
    CHECK(ops.Run() == error);
    CHECK(ops.link_calls == 1);
    CHECK(ops.unlink_calls == 0);
  }
}

REX_TEST_CASE("host move: a failed removal of the old name leaves both names", "[filesystem][host]") {
  FakeOps ops;
  ops.native_error = ENOSYS;
  ops.unlink_error = EACCES;
  CHECK(ops.Run() == EACCES);
  CHECK(ops.link_calls == 1);
  CHECK(ops.unlink_calls == 1);
  CHECK(ops.last_unlink == "save.tmp");
}

REX_TEST_CASE("host move: other exclusive move errors are not retried", "[filesystem][host]") {
  for (const int error : {EACCES, EXDEV, EIO, EROFS}) {
    FakeOps ops;
    ops.native_error = error;
    CHECK(ops.Run() == error);
    CHECK(ops.stat_calls == 0);
    CHECK(ops.link_calls == 0);
    CHECK(ops.unlink_calls == 0);
  }
}

REX_TEST_CASE("host move: a missing source stops before linking", "[filesystem][host]") {
  FakeOps ops;
  ops.native_error = ENOSYS;
  ops.stat_error = ENOENT;
  CHECK(ops.Run() == ENOENT);
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
}

#if !defined(_WIN32)
namespace {

struct PosixMove {
  bool directory = false;
  bool fail_unlink = false;

  static int Native(void*, const char*, const char*) { return ENOSYS; }

  static int Stat(void* context, const char* path, bool* is_directory) {
    struct stat st {};
    if (lstat(path, &st) != 0) {
      return errno;
    }
    *is_directory = S_ISDIR(st.st_mode);
    return 0;
  }

  static int Link(void*, const char* from, const char* to) {
    return link(from, to) == 0 ? 0 : errno;
  }

  static int Unlink(void* context, const char* path) {
    if (static_cast<PosixMove*>(context)->fail_unlink) {
      return EACCES;
    }
    return unlink(path) == 0 ? 0 : errno;
  }

  int Run(const std::filesystem::path& from, const std::filesystem::path& to) {
    const NoReplaceMoveOps kOps{&Native, &Stat, &Link, &Unlink, this};
    return MoveNoReplace(from.c_str(), to.c_str(), kOps);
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

}  // namespace

REX_TEST_CASE("host move: on POSIX a file moves without an exclusive rename", "[filesystem][host]") {
  const std::filesystem::path folder =
      std::filesystem::temp_directory_path() / "rex_host_move_test";
  std::filesystem::remove_all(folder);
  REQUIRE(std::filesystem::create_directories(folder));
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "new save");

  PosixMove move;
  CHECK(move.Run(from, to) == 0);
  CHECK_FALSE(std::filesystem::exists(from));
  CHECK(ReadFile(to) == "new save");

  // A second move to the same destination must leave its contents alone.
  WriteFile(from, "other save");
  CHECK(move.Run(from, to) == EEXIST);
  CHECK(ReadFile(from) == "other save");
  CHECK(ReadFile(to) == "new save");
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX a folder cannot use the fallback", "[filesystem][host]") {
  const std::filesystem::path folder =
      std::filesystem::temp_directory_path() / "rex_host_move_folder_test";
  std::filesystem::remove_all(folder);
  const auto from = folder / "old";
  const auto to = folder / "new";
  REQUIRE(std::filesystem::create_directories(from));
  WriteFile(from / "file.bin", "contents");

  PosixMove move;
  CHECK(move.Run(from, to) == ENOTSUP);
  CHECK(std::filesystem::exists(from / "file.bin"));
  CHECK_FALSE(std::filesystem::exists(to));
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX a failed removal leaves the destination link", "[filesystem][host]") {
  const std::filesystem::path folder =
      std::filesystem::temp_directory_path() / "rex_host_move_rollback_test";
  std::filesystem::remove_all(folder);
  REQUIRE(std::filesystem::create_directories(folder));
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");

  PosixMove move;
  move.fail_unlink = true;
  CHECK(move.Run(from, to) == EACCES);
  CHECK(std::filesystem::exists(from));
  CHECK(std::filesystem::exists(to));
  CHECK(ReadFile(from) == "save");
  CHECK(ReadFile(to) == "save");
  CHECK(std::filesystem::equivalent(from, to));
  std::filesystem::remove_all(folder);
}
#endif
