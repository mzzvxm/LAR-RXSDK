#pragma once

#include <cerrno>

namespace rex::filesystem {

// Host file system operations used by a move. Each callback returns 0 on success or an errno value.
struct HostMoveOps {
  int (*exclusive_move)(void* context, const char* from, const char* to) = nullptr;
  int (*destination_exists)(void* context, const char* path) = nullptr;
  int (*rename)(void* context, const char* from, const char* to) = nullptr;
  void* context = nullptr;
};

// True for the errors a platform returns when it does not have an exclusive rename.
inline bool NoNativeExclusiveMove(int error) {
  return error == EINVAL || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP;
}

// Moves a file or folder. A move that may replace the destination is a plain replacing rename, so a
// target that appeared after the caller looked is replaced as the caller asked. A move that must
// keep the destination uses the platform's exclusive rename when it has one; otherwise it checks
// that the destination is free and then renames. Files and folders follow the same rules, and no
// link or unlink is used, so a move never leaves two names for one file behind.
inline int MoveHostPath(const char* from, const char* to, bool replace_existing,
                        const HostMoveOps& ops) {
  if (replace_existing) {
    return ops.rename(ops.context, from, to);
  }
  const int exclusive = ops.exclusive_move(ops.context, from, to);
  if (exclusive == 0) {
    return 0;
  }
  if (!NoNativeExclusiveMove(exclusive)) {
    return exclusive;
  }
  if (const int error = ops.destination_exists(ops.context, to); error != 0) {
    return error;
  }
  return ops.rename(ops.context, from, to);
}

}  // namespace rex::filesystem
