#include "platform/FilePath.h"
#include "platform/vita/Storage.h"

#include <cerrno>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/wait.h>

bool interrupt_next_flush = false;
bool reject_staging_cleanup = false;
const char* unreadable_live_after_delete = nullptr;
bool removed_backup = false;

extern "C" int __real_stat(const char* path, struct stat* info);
extern "C" int __wrap_stat(const char* path, struct stat* info) {
  if (removed_backup && unreadable_live_after_delete && std::strcmp(path, unreadable_live_after_delete) == 0) {
    errno = EIO;
    return -1;
  }
  return __real_stat(path, info);
}

extern "C" int __real_remove(const char* path);
extern "C" int __wrap_remove(const char* path) {
  if (reject_staging_cleanup && std::strstr(path, ".twill-new")) {
    errno = EACCES;
    return -1;
  }
  const int result = __real_remove(path);
  if (result == 0 && unreadable_live_after_delete && std::strstr(path, ".twill-backup")) removed_backup = true;
  return result;
}

extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
  if (interrupt_next_flush) _exit(47);
  return __real_fsync(fd);
}
#endif

namespace {

void require(bool ok, const char* message) {
  if (ok) return;
  std::fprintf(stderr, "%s\n", message);
  std::exit(1);
}

std::string read(const std::string& path) {
  FILE* f = twill::vita::open_saved_file(path);
  if (!f) return {};
  char data[20];
  const size_t size = std::fread(data, 1, sizeof data, f);
  std::fclose(f);
  return std::string(data, size);
}

}

int main() {
  require(twill::path_root_length("ux0:/data/project.twill", true) == 5, "recognize a Vita mount");
  require(twill::path_root_length("/home/project.twill") == 1, "recognize a Unix root");
  require(twill::path_root_length("Kit:/kick.wav") == 0, "a colon folder stays relative on the host");
  require(twill::path_root_length("samples/a:b.wav") == 0, "keep relative sample paths relative");
  char folder[] = "/tmp/twill-vita-storage-XXXXXX";
  require(mkdtemp(folder) != nullptr, "create fixture directory");
  const std::string dir = std::string(folder) + "/";
  const std::string path = dir + "example.twill";
  const std::string backup = dir + ".example.twill.twill-backup";
  const std::string staging = dir + ".example.twill.twill-new";
  require(twill::vita::write_saved_file(path, {'o', 'l', 'd'}), "save an initial project");
  require(read(path) == "old", "read the original bytes");

  require(mkdir(staging.c_str(), 0755) == 0, "block the staging write");
  require(!twill::vita::write_saved_file(path, {'n', 'e', 'w'}), "report failure to stage");
  require(read(path) == "old", "failed staging leaves the original readable");
  require(rmdir(staging.c_str()) == 0, "clear the staging obstruction");
  require(mkdir(backup.c_str(), 0755) == 0, "block the rename to backup");
  require(!twill::vita::write_saved_file(path, {'n', 'e', 'w'}), "report the blocked backup");
  require(read(path) == "old", "failed backup leaves the original readable");
  require(rmdir(backup.c_str()) == 0, "clear the backup obstruction");

  require(std::rename(path.c_str(), backup.c_str()) == 0, "recreate an interrupted replacement");
  FILE* partial = std::fopen(staging.c_str(), "wb");
  require(partial != nullptr && std::fputs("partial", partial) >= 0 && std::fclose(partial) == 0,
          "seed an abandoned temporary file");
  require(read(path) == "old", "read the last complete save when only the backup survives");
  require(twill::vita::recovered_name(dir, ".example.twill.twill-backup") == "example.twill",
          "a recoverable save is still discoverable");
  require(twill::vita::recovered_name(dir, ".example.twill.twill-new").empty(), "hide partial data");
  require(twill::vita::write_saved_file(path, {'n', 'e', 'w'}), "retry the interrupted save");
  require(read(path) == "new", "read the replacement bytes");

  FILE* stale = std::fopen(backup.c_str(), "wb");
  require(stale != nullptr && std::fputs("old", stale) >= 0 && std::fclose(stale) == 0, "seed a stale backup");
#ifdef __linux__
  const pid_t writer = fork();
  require(writer >= 0, "start the interrupted writer");
  if (writer == 0) {
    interrupt_next_flush = true;
    twill::vita::write_saved_file(path, {'t', 'h', 'i', 'r', 'd'});
    _exit(1);
  }
  int status = 0;
  require(waitpid(writer, &status, 0) == writer && WIFEXITED(status) && WEXITSTATUS(status) == 47,
          "the process stopped while flushing the next staging file");
  require(std::rename(path.c_str(), (dir + "moved.twill").c_str()) == 0, "move the completed project away");
  require(read(path).empty(), "interrupted staging cannot mark an unrelated older backup as recoverable");
  require(std::rename((dir + "moved.twill").c_str(), path.c_str()) == 0, "return the moved project");
#endif
  require(read(path) == "new", "the completed replacement takes precedence over a stale backup");
  require(twill::vita::recovered_name(dir, ".example.twill.twill-backup").empty(), "hide duplicate backup");
  require(twill::vita::remove_saved_file(path), "delete the project and its backup");
  require(read(path).empty(), "a deleted project does not reappear");
  require(twill::vita::write_saved_file(path, {'o', 'l', 'd'}), "save a second project");
  require(std::rename(path.c_str(), backup.c_str()) == 0, "leave a backup after publication");
  require(read(path).empty(), "a stranded backup alone cannot resurrect a removed project");
  require(twill::vita::recovered_name(dir, ".example.twill.twill-backup").empty(), "hide a stranded backup");
  require(twill::vita::write_saved_file(path, {'n', 'e', 'w'}), "save over a stranded backup");
  require(read(path) == "new", "read the new project");
  require(twill::vita::remove_saved_file(path), "delete the second project");
#ifdef __linux__
  require(twill::vita::write_saved_file(path, {'o', 'l', 'd'}), "save a project for recovered-only deletion");
  require(std::rename(path.c_str(), backup.c_str()) == 0, "leave the last complete save in its backup");
  FILE* pending = std::fopen(staging.c_str(), "wb");
  require(pending != nullptr && std::fclose(pending) == 0, "leave a staging marker");
  reject_staging_cleanup = true;
  unreadable_live_after_delete = path.c_str();
  require(twill::vita::remove_saved_file(path), "a recovered save deletion commits when the backup is removed");
  unreadable_live_after_delete = nullptr;
  require(read(path).empty(), "the failed cleanup did not preserve the deleted project");
  reject_staging_cleanup = false;
  require(std::remove(staging.c_str()) == 0, "clean up the abandoned staging file");
#endif
  require(rmdir(folder) == 0, "remove the empty fixture directory");
}
