#include "platform/vita/Storage.h"

#include <cerrno>
#include <string_view>

#include <sys/stat.h>
#include <unistd.h>

namespace twill::vita {
namespace {

constexpr std::string_view kBackup = ".twill-backup";
constexpr std::string_view kNew = ".twill-new";

enum class FileState { Missing, Regular, Other };

FileState file_state(const std::string& path) {
  struct stat info;
  if (stat(path.c_str(), &info) == 0) return S_ISREG(info.st_mode) ? FileState::Regular : FileState::Other;
  return errno == ENOENT ? FileState::Missing : FileState::Other;
}

std::string sidecar(const std::string& path, std::string_view suffix) {
  const size_t name = path.find_last_of('/') + 1;
  return (path.substr(0, name) + "." + path.substr(name)).append(suffix);
}

bool remove_if_present(const std::string& path) {
  const auto state = file_state(path);
  return state == FileState::Missing || (state == FileState::Regular && std::remove(path.c_str()) == 0);
}

bool has_interrupted_write(const std::string& path) {
  return file_state(sidecar(path, kBackup)) == FileState::Regular &&
         file_state(sidecar(path, kNew)) == FileState::Regular;
}

bool write_staged(const std::string& path, const std::vector<uint8_t>& data) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool written = std::fwrite(data.data(), 1, data.size(), f) == data.size() &&
                       std::fflush(f) == 0 && fsync(fileno(f)) == 0;
  return std::fclose(f) == 0 && written;
}

}

FILE* open_saved_file(const std::string& path, std::string* opened_path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (f) {
    if (opened_path) *opened_path = path;
    return f;
  }
  if (errno != ENOENT || !has_interrupted_write(path)) return nullptr;
  const std::string backup = sidecar(path, kBackup);
  f = std::fopen(backup.c_str(), "rb");
  if (f && opened_path) *opened_path = backup;
  return f;
}

bool write_saved_file(const std::string& path, const std::vector<uint8_t>& data) {
  const auto state = file_state(path);
  const std::string backup = sidecar(path, kBackup);
  const std::string staged = sidecar(path, kNew);
  if (state == FileState::Other || file_state(backup) == FileState::Other || file_state(staged) == FileState::Other) return false;
  const bool retry = state == FileState::Missing && has_interrupted_write(path);
  if (!retry && !remove_if_present(backup)) return false;
  if (!write_staged(staged, data)) {
    if (!retry) remove_if_present(staged);
    return false;
  }
  if (state == FileState::Regular && std::rename(path.c_str(), backup.c_str()) != 0) {
    remove_if_present(staged);
    return false;
  }
  if (std::rename(staged.c_str(), path.c_str()) != 0) return false;
  remove_if_present(backup);
  return true;
}

bool remove_saved_file(const std::string& path) {
  const std::string backup = sidecar(path, kBackup);
  const auto state = file_state(path);
  if (state == FileState::Other || (state == FileState::Missing && !has_interrupted_write(path))) return false;
  if (!remove_if_present(backup)) return false;
  if (state == FileState::Regular && std::remove(path.c_str()) != 0 && errno != ENOENT) return false;
  remove_if_present(sidecar(path, kNew));
  return true;
}

std::string recovered_name(const std::string& folder, const std::string& entry) {
  if (entry.size() <= 1 + kBackup.size() || entry.front() != '.' ||
      entry.compare(entry.size() - kBackup.size(), kBackup.size(), kBackup) != 0) return {};
  const std::string name = entry.substr(1, entry.size() - 1 - kBackup.size());
  if (name.front() == '.' || file_state(folder + name) != FileState::Missing ||
      !has_interrupted_write(folder + name)) return {};
  return name;
}

}
