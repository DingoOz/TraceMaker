// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <process.h>
#  include <windows.h>
#elif defined(__APPLE__)
#  include <mach-o/dyld.h>
#  include <unistd.h>
#else
#  include <unistd.h>
#endif

namespace tmk::platform {

// Current process ID.
inline int current_pid() {
#if defined(_WIN32)
  return ::_getpid();
#else
  return static_cast<int>(::getpid());
#endif
}

// Canonical path to the running executable, or empty on failure.
inline std::filesystem::path executable_path() {
  std::error_code ec;
#if defined(_WIN32)
  std::wstring buf(MAX_PATH, L'\0');
  for (;;) {
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0) return {};
    if (n < buf.size()) {
      buf.resize(n);
      return std::filesystem::path(buf);
    }
    buf.resize(buf.size() * 2);
  }
#elif defined(__APPLE__)
  uint32_t size = 0;
  ::_NSGetExecutablePath(nullptr, &size);
  if (size == 0) return {};
  std::string buf(size, '\0');
  if (::_NSGetExecutablePath(buf.data(), &size) != 0) return {};
  const auto p = std::filesystem::weakly_canonical(std::filesystem::path(buf.c_str()), ec);
  return ec ? std::filesystem::path(buf.c_str()) : p;
#else
  return std::filesystem::read_symlink("/proc/self/exe", ec);
#endif
}

// Set or clear an environment variable (used by tests and CLI helpers).
inline void set_env(const char* name, const char* value) {
#if defined(_WIN32)
  ::_putenv_s(name, value ? value : "");
#else
  ::setenv(name, value ? value : "", 1);
#endif
}

inline void unset_env(const char* name) {
#if defined(_WIN32)
  ::_putenv_s(name, "");
#else
  ::unsetenv(name);
#endif
}

}  // namespace tmk::platform
