#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#include "platform/vita/Diagnostics.h"
#include "platform/vita/Update.h"

namespace twill {
class App;
struct InputState;

namespace dev {
inline std::atomic<unsigned> empty{}, helper_us{};
inline unsigned now() {
  using namespace std::chrono;
  return unsigned(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

void save_counters();
void reset_counters();
void restore_counters();
void record(unsigned start, int frames, bool playing);

class Controller {
 public:
  explicit Controller(App& app);
  ~Controller();
  Controller(const Controller&) = delete;
  Controller& operator=(const Controller&) = delete;
  void poll();
  void filter(InputState& input);

 private:
  bool connect_host();
  void invite();
  void send_status(const unsigned char* request, bool accepted);
  void receive();
  void send_diagnostic(const unsigned char* request);

  Diagnostics diagnostics_;
  Update update_;
  unsigned progress_ = 0;
  bool confirmed_ = false;
  unsigned char session_[16]{};
  bool reconnect_ = false;
  bool apply(unsigned char command);

  App& app_;
  int socket_ = -1;
  bool module_ = false, network_ = false, ctl_ = false, pending_ = false;
  unsigned host_ = 0;
  bool redraw_stop_ = false, drain_input_ = false;
  unsigned sent_ = 0, first_frame_ = 0, first_empty_ = 0, target_ = 0;
  unsigned char key_[32]{}, challenge_[16]{}, ack_[8]{};
  bool accepted_ = false;
};
}
}
