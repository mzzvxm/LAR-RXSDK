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
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string_view>

#include <rex/filesystem/file_system_error.h>

#include "filesystem/host_file.h"
#endif

namespace {

using rex::filesystem::HostMoveOps;
using rex::filesystem::MoveHostPath;

struct FakeOps {
  int exclusive_error = 0;
  int source_kind = 0;
  int link_error = 0;
  int unlink_error = 0;
  int destination_error = 0;
  int rename_error = 0;
  int exclusive_calls = 0;
  int link_calls = 0;
  int unlink_calls = 0;
  int destination_calls = 0;
  int rename_calls = 0;
  std::string link_from;
  std::string link_to;
  std::string unlink_path;
  std::string checked_path;
  std::string rename_from;
  std::string rename_to;

  static FakeOps* Self(void* context) { return static_cast<FakeOps*>(context); }

  static int Exclusive(void* context, const char*, const char*) {
    FakeOps& ops = *Self(context);
    ++ops.exclusive_calls;
    return ops.exclusive_error;
  }

  static int SourceKind(void* context, const char*) {
    return Self(context)->source_kind;
  }

  static int Link(void* context, const char* from, const char* to) {
    FakeOps& ops = *Self(context);
    ++ops.link_calls;
    ops.link_from = from;
    ops.link_to = to;
    return ops.link_error;
  }

  static int Unlink(void* context, const char* path) {
    FakeOps& ops = *Self(context);
    ++ops.unlink_calls;
    ops.unlink_path = path;
    return ops.unlink_error;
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

  HostMoveOps Ops() {
    return {&Exclusive, &SourceKind, &Link, &Unlink, &Destination, &Rename, this};
  }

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
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: a taken destination with no replace stops at the exclusive move",
              "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = EEXIST;
  CHECK(ops.Run(false) == EEXIST);
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: other exclusive move errors are not retried", "[filesystem][host]") {
  for (const int error : {EACCES, EXDEV, EIO, EROFS}) {
    FakeOps ops;
    ops.exclusive_error = error;
    CHECK(ops.Run(false) == error);
    CHECK(ops.exclusive_calls == 1);
    CHECK(ops.link_calls == 0);
    CHECK(ops.destination_calls == 0);
    CHECK(ops.rename_calls == 0);
  }
}

REX_TEST_CASE("host move: without an exclusive move a file is linked and then unlinked",
              "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = ENOSYS;
  CHECK(ops.Run(false, "old-file", "new-file") == 0);
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.link_calls == 1);
  CHECK(ops.link_from == "old-file");
  CHECK(ops.link_to == "new-file");
  CHECK(ops.unlink_calls == 1);
  CHECK(ops.unlink_path == "old-file");
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: without an exclusive move a folder is checked and renamed",
              "[filesystem][host]") {
  for (const bool taken : {false, true}) {
    FakeOps ops;
    ops.exclusive_error = ENOSYS;
    ops.source_kind = 1;
    ops.destination_error = taken ? EEXIST : 0;
    CHECK(ops.Run(false, "old-folder", "new-folder") == (taken ? EEXIST : 0));
    CHECK(ops.exclusive_calls == 1);
    CHECK(ops.link_calls == 0);
    CHECK(ops.unlink_calls == 0);
    CHECK(ops.destination_calls == 1);
    CHECK(ops.checked_path == "new-folder");
    CHECK(ops.rename_calls == (taken ? 0 : 1));
  }
}

REX_TEST_CASE("host move: a competing file stops the link without deleting or renaming",
              "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = ENOSYS;
  ops.link_error = EEXIST;
  CHECK(ops.Run(false) == EEXIST);
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.link_calls == 1);
  CHECK(ops.unlink_calls == 0);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: when links are unsupported a file is checked and renamed",
              "[filesystem][host]") {
  for (const int link_error : {EPERM, EMLINK, EINVAL, ENOSYS, ENOTSUP}) {
    for (const bool taken : {false, true}) {
      FakeOps ops;
      ops.exclusive_error = ENOSYS;
      ops.link_error = link_error;
      ops.destination_error = taken ? EEXIST : 0;
      CHECK(ops.Run(false) == (taken ? EEXIST : 0));
      CHECK(ops.exclusive_calls == 1);
      CHECK(ops.link_calls == 1);
      CHECK(ops.unlink_calls == 0);
      CHECK(ops.destination_calls == 1);
      CHECK(ops.rename_calls == (taken ? 0 : 1));
    }
  }
}

REX_TEST_CASE("host move: other link errors are returned without a rename", "[filesystem][host]") {
  for (const int error : {EACCES, EROFS, EXDEV, ENOENT, EIO, ENOSPC}) {
    FakeOps ops;
    ops.exclusive_error = ENOSYS;
    ops.link_error = error;
    CHECK(ops.Run(false) == error);
    CHECK(ops.exclusive_calls == 1);
    CHECK(ops.link_calls == 1);
    CHECK(ops.unlink_calls == 0);
    CHECK(ops.destination_calls == 0);
    CHECK(ops.rename_calls == 0);
  }
}

REX_TEST_CASE("host move: a failed unlink leaves both names and deletes nothing",
              "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = ENOSYS;
  ops.unlink_error = EACCES;
  CHECK(ops.Run(false) == EACCES);
  CHECK(ops.link_calls == 1);
  CHECK(ops.unlink_calls == 1);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
}

REX_TEST_CASE("host move: a replacement is a plain rename for a free or taken destination",
              "[filesystem][host]") {
  for (const bool exclusive_available : {true, false}) {
    for (const bool taken : {false, true}) {
      for (const bool folder : {false, true}) {
        FakeOps ops;
        ops.source_kind = folder ? 1 : 0;
        ops.exclusive_error = exclusive_available ? (taken ? EEXIST : 0) : ENOSYS;
        ops.link_error = taken ? EEXIST : 0;
        ops.destination_error = taken ? EEXIST : 0;
        CHECK(ops.Run(true, folder ? "old-folder" : "old-file",
                      folder ? "new-folder" : "new-file") == 0);
        CHECK(ops.exclusive_calls == 0);
        CHECK(ops.link_calls == 0);
        CHECK(ops.unlink_calls == 0);
        CHECK(ops.destination_calls == 0);
        CHECK(ops.rename_calls == 1);
        CHECK(ops.rename_from == (folder ? "old-folder" : "old-file"));
        CHECK(ops.rename_to == (folder ? "new-folder" : "new-file"));
      }
    }
  }
}

REX_TEST_CASE("host move: a destination check failure stops before renaming", "[filesystem][host]") {
  FakeOps ops;
  ops.exclusive_error = ENOSYS;
  ops.source_kind = 1;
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
      ops.source_kind = replace_existing ? 0 : 1;
      ops.rename_error = error;
      CHECK(ops.Run(replace_existing) == error);
      CHECK(ops.rename_calls == 1);
    }
  }
}

REX_TEST_CASE("host move: a missing source is reported before links or the destination check",
              "[filesystem][host]") {
  for (const int error : {ENOENT, EACCES}) {
    FakeOps ops;
    ops.exclusive_error = ENOSYS;
    ops.source_kind = -error;
    ops.link_error = EPERM;
    ops.destination_error = EEXIST;
    CHECK(ops.Run(false) == error);
    CHECK(ops.exclusive_calls == 1);
    CHECK(ops.link_calls == 0);
    CHECK(ops.destination_calls == 0);
    CHECK(ops.rename_calls == 0);
  }
}

#if !defined(_WIN32)
namespace {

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

struct RealOps {
  bool exclusive_available = true;
  bool publish_in_exclusive = false;
  bool publish_in_source_check = false;
  std::filesystem::path publish_path;
  std::string publish_text = "other writer";
  int link_error = 0;
  int unlink_error = 0;
  int exclusive_calls = 0;
  int link_calls = 0;
  int unlink_calls = 0;
  int destination_calls = 0;
  int rename_calls = 0;

  void Publish() const {
    if (!publish_path.empty()) WriteFile(publish_path, publish_text);
  }

  static RealOps* Self(void* context) { return static_cast<RealOps*>(context); }

  static int Exclusive(void* context, const char* from, const char* to) {
    RealOps& ops = *Self(context);
    ++ops.exclusive_calls;
    if (ops.publish_in_exclusive) ops.Publish();
    if (!ops.exclusive_available) return ENOSYS;
#if defined(__linux__)
    return renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0 ? 0 : errno;
#elif defined(__APPLE__)
    return renamex_np(from, to, RENAME_EXCL) == 0 ? 0 : errno;
#else
    (void)from;
    (void)to;
    return ENOSYS;
#endif
  }

  static int SourceKind(void* context, const char* path) {
    RealOps& ops = *Self(context);
    struct stat st {};
    if (lstat(path, &st) != 0) return -errno;
    const int kind = S_ISDIR(st.st_mode) ? 1 : 0;
    if (ops.publish_in_source_check) ops.Publish();
    return kind;
  }

  static int Link(void* context, const char* from, const char* to) {
    RealOps& ops = *Self(context);
    ++ops.link_calls;
    if (ops.link_error != 0) return ops.link_error;
    return link(from, to) == 0 ? 0 : errno;
  }

  static int Unlink(void* context, const char* path) {
    RealOps& ops = *Self(context);
    ++ops.unlink_calls;
    if (ops.unlink_error != 0) return ops.unlink_error;
    return unlink(path) == 0 ? 0 : errno;
  }

  static int Destination(void* context, const char* path) {
    ++Self(context)->destination_calls;
    struct stat st {};
    if (lstat(path, &st) == 0) {
      return EEXIST;
    }
    return errno == ENOENT ? 0 : errno;
  }

  static int Rename(void* context, const char* from, const char* to) {
    ++Self(context)->rename_calls;
    return rename(from, to) == 0 ? 0 : errno;
  }

  int Run(const std::filesystem::path& from, const std::filesystem::path& to,
          bool replace_existing) {
    const HostMoveOps kOps{&Exclusive, &SourceKind, &Link, &Unlink, &Destination, &Rename, this};
    return MoveHostPath(from.c_str(), to.c_str(), replace_existing, kOps);
  }
};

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
        CHECK(ops.link_calls == 0);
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

REX_TEST_CASE("host move: on POSIX a missing source is reported before links or a rename",
              "[filesystem][host]") {
  const auto folder = FreshFolder("missing");
  WriteFile(folder / "new.bin", "existing");
  RealOps ops;
  ops.exclusive_available = false;
  ops.link_error = EPERM;
  CHECK(ops.Run(folder / "absent.bin", folder / "new.bin", false) == ENOENT);
  CHECK(ReadFile(folder / "new.bin") == "existing");
  CHECK(ops.link_calls == 0);
  CHECK(ops.destination_calls == 0);
  CHECK(ops.rename_calls == 0);
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: HostMove reports a missing source as not found", "[filesystem][host]") {
  const auto folder = FreshFolder("host_missing");
  WriteFile(folder / "new.bin", "existing");
  auto moved = rex::filesystem::HostMove(folder / "absent.bin", folder / "new.bin", false);
  REQUIRE_FALSE(moved);
  CHECK(rex::filesystem::CodeOf(moved.error()) == rex::filesystem::FileSystemError::kNotFound);
  CHECK(ReadFile(folder / "new.bin") == "existing");
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: HostMove moves files and folders, keeps a taken name and replaces when allowed",
              "[filesystem][host]") {
  {
    const auto folder = FreshFolder("hostmove_file");
    const auto from = folder / "old.bin";
    const auto to = folder / "new.bin";
    WriteFile(from, "save");
    REQUIRE(rex::filesystem::HostMove(from, to, false));
    CHECK_FALSE(std::filesystem::exists(from));
    CHECK(ReadFile(to) == "save");
    std::filesystem::remove_all(folder);
  }
  {
    const auto folder = FreshFolder("hostmove_folder");
    const auto from = folder / "old";
    const auto to = folder / "new";
    std::filesystem::create_directories(from);
    WriteFile(from / "file.bin", "contents");
    REQUIRE(rex::filesystem::HostMove(from, to, false));
    CHECK_FALSE(std::filesystem::exists(from));
    CHECK(ReadFile(to / "file.bin") == "contents");
    std::filesystem::remove_all(folder);
  }
  {
    const auto folder = FreshFolder("hostmove_taken");
    const auto from = folder / "old.bin";
    const auto to = folder / "new.bin";
    WriteFile(from, "save");
    WriteFile(to, "existing");
    auto moved = rex::filesystem::HostMove(from, to, false);
    REQUIRE_FALSE(moved);
    CHECK(rex::filesystem::CodeOf(moved.error()) == rex::filesystem::FileSystemError::kExists);
    CHECK(ReadFile(from) == "save");
    CHECK(ReadFile(to) == "existing");
    std::filesystem::remove_all(folder);
  }
  {
    const auto folder = FreshFolder("hostmove_replace");
    const auto from = folder / "old.bin";
    const auto to = folder / "new.bin";
    WriteFile(from, "save");
    WriteFile(to, "existing");
    REQUIRE(rex::filesystem::HostMove(from, to, true));
    CHECK_FALSE(std::filesystem::exists(from));
    CHECK(ReadFile(to) == "save");
    std::filesystem::remove_all(folder);
  }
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
  CHECK(ops.exclusive_calls == 0);
  CHECK(ops.link_calls == 0);
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX a competing file after the check survives the exclusive move",
              "[filesystem][host]") {
  const auto folder = FreshFolder("race_exclusive");
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");
  RealOps ops;
  ops.exclusive_available = true;
  ops.publish_in_exclusive = true;
  ops.publish_path = to;
  CHECK(ops.Run(from, to, false) == EEXIST);
  CHECK(ReadFile(from) == "save");
  CHECK(ReadFile(to) == "other writer");
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.link_calls == 0);
  CHECK(ops.unlink_calls == 0);
  CHECK(ops.rename_calls == 0);
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX a competing file after the check survives the hard link",
              "[filesystem][host]") {
  const auto folder = FreshFolder("race_link");
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");
  RealOps ops;
  ops.exclusive_available = false;
  ops.publish_in_source_check = true;
  ops.publish_path = to;
  CHECK(ops.Run(from, to, false) == EEXIST);
  CHECK(ReadFile(from) == "save");
  CHECK(ReadFile(to) == "other writer");
  CHECK(ops.exclusive_calls == 1);
  CHECK(ops.link_calls == 1);
  CHECK(ops.unlink_calls == 0);
  CHECK(ops.rename_calls == 0);
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX a failed unlink leaves both names and deletes nothing",
              "[filesystem][host]") {
  const auto folder = FreshFolder("unlink_error");
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");
  RealOps ops;
  ops.exclusive_available = false;
  ops.unlink_error = EACCES;
  CHECK(ops.Run(from, to, false) == EACCES);
  CHECK(std::filesystem::exists(from));
  CHECK(std::filesystem::exists(to));
  std::error_code ec;
  CHECK((std::filesystem::equivalent(from, to, ec) && !ec));
  CHECK(ReadFile(from) == "save");
  CHECK(ReadFile(to) == "save");
  CHECK(ops.unlink_calls == 1);
  CHECK(ops.rename_calls == 0);
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX without hard links a free destination is checked and renamed",
              "[filesystem][host]") {
  const auto folder = FreshFolder("no_links");
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");
  RealOps ops;
  ops.exclusive_available = false;
  ops.link_error = EPERM;
  CHECK(ops.Run(from, to, false) == 0);
  CHECK_FALSE(std::filesystem::exists(from));
  CHECK(ReadFile(to) == "save");
  CHECK(ops.destination_calls == 1);
  CHECK(ops.rename_calls == 1);
  std::filesystem::remove_all(folder);
}

REX_TEST_CASE("host move: on POSIX without hard links a taken destination is never renamed",
              "[filesystem][host]") {
  const auto folder = FreshFolder("no_links_taken");
  const auto from = folder / "old.bin";
  const auto to = folder / "new.bin";
  WriteFile(from, "save");
  WriteFile(to, "existing");
  RealOps ops;
  ops.exclusive_available = false;
  ops.link_error = EPERM;
  CHECK(ops.Run(from, to, false) == EEXIST);
  CHECK(ReadFile(from) == "save");
  CHECK(ReadFile(to) == "existing");
  CHECK(ops.rename_calls == 0);
  std::filesystem::remove_all(folder);
}
#endif
