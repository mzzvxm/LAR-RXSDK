#pragma once

#include <cerrno>

namespace rex::filesystem {

// Host file system operations used by a move. Each callback returns 0 on success or an errno value,
// except source_kind which returns 0 for a file, 1 for a folder, or -errno when the source is
// unreadable.
struct HostMoveOps {
  int (*exclusive_move)(void* context, const char* from, const char* to) = nullptr;
  int (*source_kind)(void* context, const char* path) = nullptr;
  int (*link)(void* context, const char* from, const char* to) = nullptr;
  int (*unlink)(void* context, const char* from) = nullptr;
  int (*destination_exists)(void* context, const char* path) = nullptr;
  int (*rename)(void* context, const char* from, const char* to) = nullptr;
  void* context = nullptr;
};

// True for the errors a platform returns when it does not have an exclusive rename.
inline bool NoNativeExclusiveMove(int error) {
  return error == EINVAL || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP;
}

// True for the errors a platform returns when a hard link cannot be made from this source.
inline bool NoHardLink(int error) {
  return error == EPERM || error == EMLINK || error == EINVAL || error == ENOSYS ||
         error == ENOTSUP || error == EOPNOTSUPP;
}

// Moves a file or folder. A move that may replace the destination is a plain replacing rename, so a
// target that appeared after the caller looked is replaced as the caller asked.
//
// A move that must keep the destination uses the platform's exclusive rename when it has one. When
// it does not, a regular file is moved with a hard link and then the old name is removed. No
// rollback deletes the new name: if removing the old name fails, or the process stops between the
// link and the unlink, both names stay and refer to the same file, so a later write to one is seen
// under the other. Nothing tidies the pair at the next start; a write or truncate of a file with
// more than one link in the write folder first gives the path a file of its own. A folder has no
// link step and goes straight to the check and rename below.
//
// When the platform has no exclusive rename, the source is checked before any link or destination
// check, so a missing source reports ENOENT.
//
// If the system has neither an exclusive rename nor hard links, the destination is checked and then
// renamed. Another writer can create the destination between the check and the rename, and its file
// is then replaced.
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
  int kind = 0;
  if (ops.source_kind) {
    kind = ops.source_kind(ops.context, from);
    if (kind < 0) {
      return -kind;
    }
  }
  const bool folder = kind == 1;
  if (!folder && ops.link && ops.unlink) {
    const int linked = ops.link(ops.context, from, to);
    if (linked == 0) {
      const int unlinked = ops.unlink(ops.context, from);
      return unlinked == 0 ? 0 : unlinked;
    }
    if (linked == EEXIST || !NoHardLink(linked)) {
      return linked;
    }
  }
  // Neither an exclusive rename nor a hard link works here: check the destination and rename.
  // Another writer can create the destination between the check and the rename and have its file
  // replaced.
  if (const int error = ops.destination_exists(ops.context, to); error != 0) {
    return error;
  }
  return ops.rename(ops.context, from, to);
}

}  // namespace rex::filesystem
