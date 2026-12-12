#pragma once

#include <memory>

namespace twill::dev {
unsigned build();
void boot_update();
bool confirm_update();

class Update {
 public:
  bool receive(const unsigned char* body, unsigned count);
  void cancel();
  unsigned offset() const { return received_; }
  int status() const { return status_; }
  bool ready() const { return status_ == 1; }
  bool active() const { return bool(bytes_); }
  void launch();

 private:
  bool fail(int reason);
  std::unique_ptr<unsigned char[]> bytes_;
  unsigned received_ = 0;
  unsigned size_ = 0;
  int status_ = 0;
  unsigned char manifest_[116]{};
};
}
