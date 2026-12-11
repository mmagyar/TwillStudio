#pragma once

#include <string_view>

namespace twill {

#ifdef __vita__
inline constexpr bool kVitaMountPaths = true;
#else
inline constexpr bool kVitaMountPaths = false;
#endif

inline size_t path_root_length(std::string_view path, bool vita_mounts = kVitaMountPaths) {
  if (path.empty()) return 0;
  if (path.front() == '/') return 1;
  if (!vita_mounts) return 0;
  const size_t colon = path.find(':');
  if (colon == 0 || colon == path.npos || colon + 1 == path.size() || path[colon + 1] != '/') return 0;
  for (char c : path.substr(0, colon)) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return 0;
  }
  return colon + 2;
}

}
