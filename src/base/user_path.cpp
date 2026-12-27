/**
 * @file        base/user_path.cpp
 *
 * @brief       The folders that carry the user's name, for PathRedactor.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/logging/user_path.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <string_view>

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include "platform_win.h"

#include <shlobj.h>
#else
#include <pwd.h>
#include <unistd.h>

#include <array>
#include <cstdlib>
#include <system_error>
#endif

namespace rex::log {

namespace {

std::atomic<const PathRedactor*> g_built{nullptr};

#if REX_PLATFORM_WIN32

std::string Encode(const std::wstring& text, UINT code_page) {
  const int size = WideCharToMultiByte(code_page, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  std::string out(size > 0 ? size : 0, '\0');
  if (size > 0) {
    WideCharToMultiByte(code_page, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
  }
  return out;
}

// Lines carry paths as UTF-8 or, from std::filesystem::path::string(), in the ANSI code page.
void AddSpelling(PathRedactor& redactor, const std::wstring& folder, std::string_view replacement) {
  std::wstring lower = folder;
  std::wstring upper = folder;
  CharLowerBuffW(lower.data(), static_cast<DWORD>(lower.size()));
  CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
  redactor.Add(Encode(lower, CP_UTF8), Encode(upper, CP_UTF8), replacement);
  redactor.Add(Encode(lower, CP_ACP), Encode(upper, CP_ACP), replacement);
}

void AddFolder(PathRedactor& redactor, const std::wstring& folder, std::string_view replacement) {
  if (folder.empty()) {
    return;
  }
  AddSpelling(redactor, folder, replacement);
  std::wstring short_form(32768, L'\0');
  const DWORD size =
      GetShortPathNameW(folder.c_str(), short_form.data(), static_cast<DWORD>(short_form.size()));
  if (size > 0 && size < short_form.size()) {
    short_form.resize(size);
    AddSpelling(redactor, short_form, replacement);
  }
}

std::wstring KnownFolder(const KNOWNFOLDERID& id) {
  std::wstring result;
  PWSTR path = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &path))) {
    result = path;
  }
  CoTaskMemFree(path);
  return result;
}

void AddUserFolders(PathRedactor& redactor) {
  constexpr std::string_view kHome = "%USERPROFILE%";
  std::wstring variable(32768, L'\0');
  const DWORD size =
      GetEnvironmentVariableW(L"USERPROFILE", variable.data(), static_cast<DWORD>(variable.size()));
  variable.resize(size < variable.size() ? size : 0);
  const std::wstring profile = KnownFolder(FOLDERID_Profile);
  AddFolder(redactor, variable, kHome);
  AddFolder(redactor, profile, kHome);

  // A Documents folder moved out of the profile, to another drive or a share, can carry the name.
  const std::wstring documents = KnownFolder(FOLDERID_Documents);
  const bool inside =
      !profile.empty() && documents.size() > profile.size() && documents[profile.size()] == L'\\' &&
      CompareStringOrdinal(documents.data(), static_cast<int>(profile.size()), profile.data(),
                           static_cast<int>(profile.size()), TRUE) == CSTR_EQUAL;
  if (!inside) {
    AddFolder(redactor, documents, "%USERPROFILE%\\Documents");
  }
}

#else

void AddFolder(PathRedactor& redactor, const char* folder) {
  if (!folder || !*folder) {
    return;
  }
  redactor.Add(folder, folder, "~");
  // Where the home folder is reached through a link, both spellings show up in paths.
  std::error_code ec;
  const std::filesystem::path real = std::filesystem::canonical(folder, ec);
  if (!ec) {
    redactor.Add(real.native(), real.native(), "~");
  }
}

void AddUserFolders(PathRedactor& redactor) {
  AddFolder(redactor, std::getenv("HOME"));
  passwd entry{};
  passwd* found = nullptr;
  std::array<char, 4096> buffer{};
  if (getpwuid_r(getuid(), &entry, buffer.data(), buffer.size(), &found) == 0 && found) {
    AddFolder(redactor, found->pw_dir);
  }
}

#endif

}  // namespace

const PathRedactor& UserPathRedactor() {
  // Never destroyed: lines are still logged while statics are torn down.
  static const PathRedactor* const redactor = [] {
    auto* built = new PathRedactor;
    AddUserFolders(*built);
    g_built.store(built, std::memory_order_release);
    return built;
  }();
  return *redactor;
}

const PathRedactor* UserPathRedactorIfBuilt() {
  return g_built.load(std::memory_order_acquire);
}

}  // namespace rex::log
