#pragma once

#include <cerrno>

namespace rex::filesystem {

// Host file system operations used by a move that must never replace an existing destination.
// Each callback returns 0 on success or an errno value.
struct NoReplaceMoveOps {
  int (*native_move)(void* context, const char* from, const char* to) = nullptr;
  int (*is_directory)(void* context, const char* path, bool* is_directory) = nullptr;
  int (*link)(void* context, const char* from, const char* to) = nullptr;
  int (*unlink)(void* context, const char* path) = nullptr;
  void* context = nullptr;
};

// True for the errors a platform returns when it has no exclusive rename.
inline bool NoNativeExclusiveMove(int error) {
  return error == EINVAL || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP;
}

// Moves a file or folder without replacing an existing destination.
//
// A platform with an exclusive move does the whole job atomically. Otherwise regular files move
// through a hard link and the removal of the old name, which is also atomic in effect: the link
// fails with EEXIST when the destination exists. Folders and filesystems without hard links fail
// with ENOTSUP instead of checking the destination and then renaming, which would let a file
// created by another writer be replaced. If removing the old name fails after the link succeeds,
// both names stay so the destination, which another writer may have replaced, is never unlinked.
inline int MoveNoReplace(const char* from, const char* to, const NoReplaceMoveOps& ops) {
  const int native = ops.native_move(ops.context, from, to);
  if (native == 0) {
    return 0;
  }
  if (!NoNativeExclusiveMove(native)) {
    return native;
  }
  bool directory = false;
  if (const int error = ops.is_directory(ops.context, from, &directory); error != 0) {
    return error;
  }
  if (directory) {
    return ENOTSUP;
  }
  const int linked = ops.link(ops.context, from, to);
  if (linked == 0) {
    return ops.unlink(ops.context, from);
  }
  if (linked == EPERM || linked == EMLINK || NoNativeExclusiveMove(linked)) {
    return ENOTSUP;
  }
  return linked;
}

}  // namespace rex::filesystem
