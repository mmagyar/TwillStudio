#pragma once

#include <cstdio>

namespace twill::dev {

FILE* start_log();
bool log_unavailable();

class Diagnostics {
 public:
  Diagnostics() = default;
  ~Diagnostics();
  Diagnostics(const Diagnostics&) = delete;
  Diagnostics& operator=(const Diagnostics&) = delete;

  void discover();
  int read(unsigned file, unsigned offset, unsigned char* output, unsigned capacity, unsigned& total);

 private:
  FILE* files_[3]{};
  unsigned sizes_[3]{};
};

}
