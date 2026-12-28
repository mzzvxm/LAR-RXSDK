#include "filesystem/host_file.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <format>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__ANDROID__)
#include <sys/syscall.h>
#endif

#include <rex/chrono.h>
#include <rex/platform.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_open.h>
#include <rex/string/text.h>

#include "filesystem/host_move_no_replace.h"

namespace rex::filesystem {

namespace {

u64 ToFileTime(time_t seconds) {
  return WinSystemClock::ToFileTime(
      WinSystemClock::from_sys(std::chrono::sys_seconds{std::chrono::seconds{seconds}}));
}

HostFileStat FromStat(std::filesystem::path name, const struct stat& st) {
  HostFileStat info;
  info.name = std::move(name);
  info.directory = S_ISDIR(st.st_mode);
  info.size = info.directory ? 0 : static_cast<u64>(st.st_size);
  info.create_time = ToFileTime(st.st_ctime);
  info.access_time = ToFileTime(st.st_atime);
  info.write_time = ToFileTime(st.st_mtime);
  info.device = static_cast<u64>(st.st_dev);
  info.inode = static_cast<u64>(st.st_ino);
  return info;
}

rex::Error HostError(std::string_view what, const std::filesystem::path& path) {
  return BuildError(
      FileSystemError::kIO,
      std::format("{} '{}' failed, {}", what, string::PathToUTF8(path), std::strerror(errno)));
}

int PlainRename(void* /*context*/, const char* from, const char* to) {
  return rename(from, to) == 0 ? 0 : errno;
}

int SourceKind(void* /*context*/, const char* path) {
  struct stat st{};
  if (lstat(path, &st) != 0) {
    return -errno;
  }
  return S_ISDIR(st.st_mode) ? 1 : 0;
}

int HardLink(void* /*context*/, const char* from, const char* to) {
  return link(from, to) == 0 ? 0 : errno;
}

int RemoveLink(void* /*context*/, const char* path) {
  return unlink(path) == 0 ? 0 : errno;
}

int NativeExclusiveMove(void* /*context*/, const char* from, const char* to) {
#if defined(__ANDROID__)
  // Bionic declares renameat2 only from API 30; the syscall itself is in the kernels Android
  // devices have, and the fallback handles a kernel that does not support it.
  constexpr unsigned kRenameNoReplace = 1;
  return syscall(__NR_renameat2, AT_FDCWD, from, AT_FDCWD, to, kRenameNoReplace) == 0 ? 0 : errno;
#elif defined(__linux__)
  return renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE) == 0 ? 0 : errno;
#elif defined(__APPLE__)
  return renamex_np(from, to, RENAME_EXCL) == 0 ? 0 : errno;
#else
  (void)from;
  (void)to;
  return ENOSYS;
#endif
}

int DestinationExists(void* /*context*/, const char* path) {
  struct stat st{};
  if (lstat(path, &st) == 0) {
    return EEXIST;
  }
  return errno == ENOENT ? 0 : errno;
}

int MovePath(const std::filesystem::path& from, const std::filesystem::path& to,
             bool replace_existing) {
  constexpr HostMoveOps kOps{
      .exclusive_move = &NativeExclusiveMove,
      .source_kind = &SourceKind,
      .link = &HardLink,
      .unlink = &RemoveLink,
      .destination_exists = &DestinationExists,
      .rename = &PlainRename,
      .context = nullptr,
  };
  return MoveHostPath(from.c_str(), to.c_str(), replace_existing, kOps);
}

}  // namespace

HostFile::HostFile(Key /*key*/, std::filesystem::path path, NativeHandle native)
    : path_(std::move(path)), native_(native) {}

HostFile::~HostFile() {
  close(native_);
}

Result<std::unique_ptr<HostFile>> HostFile::OpenExisting(const std::filesystem::path& path,
                                                         Access access) {
  constexpr Access kReadRights = Access::kReadAccess | Access::kAllAccess | Access::kReadData;
  constexpr Access kWriteRights =
      Access::kWriteAccess | Access::kAllAccess | Access::kWriteData | Access::kAppendData;
  const bool want_read = (access & kReadRights) != Access::kNone;
  const bool want_write = (access & kWriteRights) != Access::kNone;
  int mode = O_RDONLY;
  if (want_read && want_write) {
    mode = O_RDWR;
  } else if (want_write) {
    mode = O_WRONLY;
  }
  const int handle = open(path.c_str(), mode);
  if (handle == -1) {
    const int error = errno;
    FileSystemError code = FileSystemError::kIO;
    if (error == ENOENT || error == ENOTDIR) {
      code = FileSystemError::kNotFound;
    } else if (error == EACCES || error == EPERM || error == EROFS) {
      code = FileSystemError::kAccessDenied;
    } else if (error == ETXTBSY) {
      code = FileSystemError::kSharingViolation;
    }
    return Err<std::unique_ptr<HostFile>>(
        BuildError(code, std::format("cannot open host file '{}', {}", string::PathToUTF8(path),
                                     std::strerror(error))));
  }
  return std::make_unique<HostFile>(Key{}, path, handle);
}

Result<size_t> HostFile::Read(u64 offset, std::span<u8> buffer) {
  const ssize_t count = pread(native_, buffer.data(), buffer.size(), static_cast<off_t>(offset));
  if (count < 0) {
    return Err<size_t>(HostError("read", path_));
  }
  return static_cast<size_t>(count);
}

Result<size_t> HostFile::Write(u64 offset, std::span<const u8> buffer) {
  const ssize_t count = pwrite(native_, buffer.data(), buffer.size(), static_cast<off_t>(offset));
  if (count < 0) {
    return Err<size_t>(HostError("write", path_));
  }
  return static_cast<size_t>(count);
}

Result<void> HostFile::SetLength(u64 length) {
  if (ftruncate(native_, static_cast<off_t>(length)) < 0) {
    return Err(HostError("set length of", path_));
  }
  return Ok();
}

Result<void> HostFile::Flush() const {
  if (fsync(native_) < 0) {
    return Err(HostError("flush", path_));
  }
  return Ok();
}

[[nodiscard]] Result<void> HostCreateNew(const std::filesystem::path& path) {
  const int handle = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
  if (handle == -1) {
    const int error = errno;
    FileSystemError code = FileSystemError::kIO;
    if (error == EEXIST) {
      code = FileSystemError::kExists;
    } else if (error == EACCES || error == EPERM || error == EROFS) {
      code = FileSystemError::kAccessDenied;
    }
    return Err(BuildError(code, std::format("cannot create host file '{}', {}",
                                            string::PathToUTF8(path), std::strerror(error))));
  }
  close(handle);
  return Ok();
}

[[nodiscard]] Result<void> HostMove(const std::filesystem::path& from,
                                    const std::filesystem::path& to, bool replace_existing) {
  const int error = MovePath(from, to, replace_existing);
  if (error == 0) {
    return Ok();
  }
  FileSystemError code = FileSystemError::kIO;
  if (error == ENOENT || error == ENOTDIR) {
    code = FileSystemError::kNotFound;
  } else if (error == EEXIST || error == ENOTEMPTY) {
    code = FileSystemError::kExists;
  } else if (error == EACCES || error == EPERM || error == EROFS) {
    code = FileSystemError::kAccessDenied;
  } else if (error == EXDEV) {
    code = FileSystemError::kNotSameDevice;
  } else if (error == ENOTSUP || error == EOPNOTSUPP || error == ENOSYS) {
    code = FileSystemError::kUnsupported;
  }
  return Err(BuildError(code, std::format("cannot move '{}' to '{}', {}", string::PathToUTF8(from),
                                          string::PathToUTF8(to), std::strerror(error))));
}

std::optional<HostFileStat> HostStat(const std::filesystem::path& path) {
  struct stat st{};
  if (stat(path.c_str(), &st) != 0) {
    return std::nullopt;
  }
#if REX_PLATFORM_MAC
  // canonical returns the name as the folder stores it, which path.filename() does not on macOS.
  std::error_code ec;
  if (const std::filesystem::path stored = std::filesystem::canonical(path, ec); !ec) {
    return FromStat(stored.filename(), st);
  }
#endif
  return FromStat(path.filename(), st);
}

std::vector<HostFileStat> HostList(const std::filesystem::path& path) {
  std::vector<HostFileStat> result;
  DIR* dir = opendir(path.c_str());
  if (!dir) {
    return result;
  }
  while (const dirent* entry = readdir(dir)) {
    if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    struct stat st{};
    if (stat((path / entry->d_name).c_str(), &st) != 0) {
      continue;
    }
    result.push_back(FromStat(entry->d_name, st));
  }
  closedir(dir);
  return result;
}

}  // namespace rex::filesystem
