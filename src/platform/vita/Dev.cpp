#include "platform/vita/Dev.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <psp2/kernel/rng.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/power.h>
#include <psp2/sysmodule.h>
#include <sodium/crypto_auth_hmacsha256.h>
#include <sodium/utils.h>
#include <sodium/crypto_aead_chacha20poly1305.h>

#include "app/App.h"
#include "app/DemoSong.h"
#include "engine/Engine.h"

namespace twill::dev {
namespace {
constexpr unsigned interval = 500000;
constexpr unsigned tag = crypto_auth_hmacsha256_BYTES;
alignas(64) unsigned char memory[256 * 1024];
std::atomic<unsigned> played{}, render_us{}, blocks{}, last_us{};

bool local(unsigned host) {
  SceNetCtlInfo ip{}, mask{};
  unsigned address = 0, subnet = 0;
  return sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &ip) == 0 &&
         sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_NETMASK, &mask) == 0 &&
         sceNetInetPton(SCE_NET_AF_INET, ip.ip_address, &address) == 1 &&
         sceNetInetPton(SCE_NET_AF_INET, mask.netmask, &subnet) == 1 &&
         subnet && address && ((host ^ address) & subnet) == 0;
}

bool private_address(const unsigned char* ip) {
  return ip[0] == 10 || (ip[0] == 192 && ip[1] == 168) ||
         (ip[0] == 172 && ip[1] >= 16 && ip[1] <= 31);
}
}

static unsigned saved_frames, saved_us, saved_blocks, saved_last, saved_helper, saved_empty;

void save_counters() {
  saved_frames = played;
  saved_us = render_us;
  saved_blocks = blocks;
  saved_last = last_us;
  saved_helper = helper_us;
  saved_empty = empty;
}

void restore_counters() {
  played = saved_frames;
  render_us = saved_us;
  blocks = saved_blocks;
  last_us = saved_last;
  helper_us = saved_helper;
  empty = saved_empty;
}

void reset_counters() {
  played = render_us = blocks = last_us = helper_us = empty = 0;
}

void record(unsigned start, int frames, bool playing) {
  unsigned us = now() - start;
  last_us.store(us, std::memory_order_relaxed);
  render_us.fetch_add(us, std::memory_order_relaxed);
  blocks.fetch_add(1, std::memory_order_relaxed);
  if (playing) played.fetch_add(frames, std::memory_order_relaxed);
}

Controller::Controller(App& app) : app_(app) {
  auto& p = app.platform();
  FILE* f = std::fopen("ux0:/data/TwillDev/pair.bin", "rb");
  unsigned char ip[4]{};
  bool ok = f && std::fread(ip, 1, 4, f) == 4 && private_address(ip) &&
            std::fread(key_, 1, sizeof key_, f) == sizeof key_ && std::fgetc(f) == EOF &&
            !std::ferror(f) && !sodium_is_zero(key_, sizeof key_);
  if (f) std::fclose(f);
  if (!ok) {
    p.log("Dev offline: missing or invalid pairing");
    return;
  }
  if (sceSysmoduleIsLoaded(SCE_SYSMODULE_NET) != 0) {
    if (sceSysmoduleLoadModule(SCE_SYSMODULE_NET) < 0) {
      p.log("Dev offline: net module unavailable");
      return;
    }
    module_ = true;
  }
  SceNetInitParam params{memory, sizeof memory, 0};
  network_ = sceNetInit(&params) == 0;
  if (!network_) {
    p.log("Dev offline: network init failed");
    return;
  }
  ctl_ = sceNetCtlInit() == 0;
  std::memcpy(&host_, ip, 4);
  if (!ctl_ || sceKernelGetRandomNumber(session_, sizeof session_) < 0 || sodium_is_zero(session_, sizeof session_)) {
    p.log("Dev offline: network or session unavailable");
    return;
  }
  confirmed_ = confirm_update();
  diagnostics_.discover();
  reconnect_ = true;
  sent_ = now() - interval;
}

bool Controller::connect_host() {
  SceNetSockaddrIn peer{};
  peer.sin_family = SCE_NET_AF_INET;
  peer.sin_len = sizeof peer;
  peer.sin_port = sceNetHtons(42836);
  std::memcpy(&peer.sin_addr, &host_, 4);
  int fd = sceNetSocket("TwillDev", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, 0);
  int nonblock = 1;
  if (fd < 0 || sceNetSetsockopt(fd, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonblock, sizeof nonblock) < 0 ||
      sceNetConnect(fd, reinterpret_cast<SceNetSockaddr*>(&peer), sizeof peer) < 0) {
    if (fd >= 0) sceNetSocketClose(fd);
    return false;
  }
  socket_ = fd;
  return true;
}

Controller::~Controller() {
  if (socket_ >= 0) sceNetSocketClose(socket_);
  if (ctl_) sceNetCtlTerm();
  if (network_) sceNetTerm();
  if (module_) sceSysmoduleUnloadModule(SCE_SYSMODULE_NET);
  sodium_memzero(key_, sizeof key_);
}

void Controller::filter(InputState& input) {
  if ((update_.active() || update_.ready()) && (input.held || input.quit_requested)) update_.cancel();
  if (!app_.dev_benchmark && !drain_input_) return;
  drain_input_ = input.held != 0;
  if ((input.held & (kStart | kSelect)) == (kStart | kSelect)) input.quit_requested = true;
  if (app_.dev_benchmark && (input.held & kStart)) apply('s');
  input.held = 0;
  input.pointer.clear();
}

void Controller::poll() {
  auto& engine = app_.engine();
  if (redraw_stop_ && !engine.transport_active()) {
    app_.invalidate_all();
    redraw_stop_ = false;
  }
  if (engine.benchmark_done()) {
    app_.dev_benchmark = false;
    app_.invalidate_all();
    app_.platform().log("Dev run frames %u empty %u (request to completion poll)", played.load() - first_frame_, empty.load() - first_empty_);
  }
  if (update_.active() && now() - progress_ > 10000000) update_.cancel();
  if (update_.ready()) {
    if (app_.dev_idle() && !app_.engine().transport_active() && app_.project() == make_demo_song())
      update_.launch();
    else update_.cancel();
  }
  if (!reconnect_) return;
  if (now() - sent_ >= interval) invite();
  else if (pending_) receive();
}

void Controller::invite() {
  sent_ = now();
  pending_ = false;
  if (!local(host_)) return;
  if (socket_ < 0 && !connect_host()) return;
  std::memset(challenge_, 0, sizeof challenge_);
  if (sceKernelGetRandomNumber(challenge_, sizeof challenge_) < 0 || sodium_is_zero(challenge_, sizeof challenge_)) {
    app_.platform().log("Dev offline: random challenge unavailable");
    sceNetSocketClose(socket_);
    socket_ = -1;
    reconnect_ = false;
    return;
  }
  unsigned char hello[17 + tag]{'T'};
  std::memcpy(hello + 1, challenge_, 16);
  crypto_auth_hmacsha256(hello + 17, hello, 17, key_);
  pending_ = sceNetSend(socket_, hello, sizeof hello, 0) == int(sizeof hello);
  if (!pending_) {
    sceNetSocketClose(socket_);
    socket_ = -1;
  }
}

void Controller::send_status(const unsigned char* request, bool accepted) {
  auto& session = app_.dev_session();
  auto& e = session.engine();
  auto audio = app_.platform().audio_info();
  unsigned char packet[512]{};
  packet[0] = 'R';
  std::memcpy(packet + 1, challenge_, 16);
  std::memcpy(packet + 17, request, 8);
  packet[25] = accepted;
  int n = std::snprintf(reinterpret_cast<char*>(packet + 26), sizeof packet - 26 - tag,
                        "play=%d bench=%d safe=%d tick=%d voices=%d workers=%d MHz=%d frames=%u blocks=%u "
                        "render_us=%u last_us=%u helper_us=%u late=%u empty=%u preferred_safe=%d queued=%d audio_ok=%d build=%u confirmed=%d offset=%u update=%d engine_hz=%d",
                        e.playing(), app_.dev_benchmark || app_.benchmarking(),
                        app_.benchmarking() ? session.safe_audio() : audio.block_frames == 1024, int(e.position()), e.active_voices(), e.workers(),
                        scePowerGetArmClockFrequency(), played.load(), blocks.load(), render_us.load(), last_us.load(),
                        helper_us.load(), unsigned(e.late_blocks()), empty.load(), app_.safe_audio(), audio.queued_frames,
                        app_.audio_ok(), build(), confirmed_, update_.offset(), update_.status(), e.sample_rate());
  if (n <= 0 || unsigned(n) >= sizeof packet - 26 - tag) return;
  n += 26;
  crypto_auth_hmacsha256(packet + n, packet, n, key_);
  sceNetSend(socket_, packet, n + tag, 0);
}

void Controller::send_diagnostic(const unsigned char* request) {
  if (app_.dev_benchmark || app_.benchmarking() || app_.engine().transport_active()) return;
  unsigned offset;
  std::memcpy(&offset, request + 26, 4);
  unsigned char data[21 + 1024];
  unsigned total = 0;
  const bool probe = request[25] == 3 && offset == 0;
  if (!probe && request[25] >= 3) return;
  int n = probe ? 0 : diagnostics_.read(request[25], offset, data + 21, 1024, total);
  if (n < 0) {
    total = UINT32_MAX;
    n = 0;
  }
  data[20] = log_unavailable();
  std::memcpy(data, session_, 16);
  std::memcpy(data + 16, &total, 4);
  unsigned char packet[30 + sizeof data + crypto_aead_chacha20poly1305_ietf_ABYTES];
  std::memcpy(packet, request, 30);
  packet[0] = 'D';
  unsigned char secret[32];
  crypto_auth_hmacsha256(secret, packet, 30, key_);
  unsigned long long bytes = 0;
  int result = crypto_aead_chacha20poly1305_ietf_encrypt(packet + 30, &bytes, data, n + 21, packet, 30,
                                                         nullptr, challenge_, secret);
  sodium_memzero(secret, sizeof secret);
  if (!result && sceNetSend(socket_, packet, 30 + bytes, 0) == int(30 + bytes) && n > 0 && offset + n < total)
    sent_ = now() - interval;
}

void Controller::receive() {
  unsigned char packet[25 + 1204 + tag + 1];
  int size = sceNetRecv(socket_, packet, sizeof packet, 0);
  if (size <= 0) return;
  int body = packet[0] == 'C' ? 26 : packet[0] == 'G' ? 30 : 0;
  if (packet[0] == 'U' && size >= 30 + int(tag) && size < int(sizeof packet)) body = size - tag;
  if (!body || size != int(body + tag) || std::memcmp(packet + 1, challenge_, 16) != 0 ||
      crypto_auth_hmacsha256_verify(packet + body, packet, body, key_) != 0) return;
  pending_ = false;
  if (!local(host_)) return;
  if (packet[0] == 'U') {
    bool idle = confirmed_ && !app_.dev_benchmark && !app_.engine().transport_active() && app_.dev_idle();
    if (idle && !update_.active()) idle = app_.project() == make_demo_song();
    bool accepted = idle && update_.receive(packet + 25, body - 25);
    send_status(packet + 17, accepted);
    if (accepted && update_.active()) {
      progress_ = now();
      invite();
    }
    return;
  }
  if (packet[0] == 'G') {
    send_diagnostic(packet);
    return;
  }
  if (packet[25] == 'w') {
    send_status(packet + 17, true);
    return;
  }
  if (std::memcmp(packet + 17, ack_, 8) != 0) {
    std::memcpy(ack_, packet + 17, 8);
    accepted_ = apply(packet[25]);
  }
  send_status(ack_, accepted_);
}

bool Controller::apply(unsigned char command) {
  auto& engine = app_.engine();
  if (command == 's') {
    app_.stop_benchmark();
    app_.dev_benchmark = false;
    if (engine.transport_active()) engine.stop();
    redraw_stop_ = true;
    return true;
  }
  if (update_.active() || update_.ready() || app_.dev_benchmark || drain_input_ || redraw_stop_ || engine.transport_active() || !app_.dev_idle()) return false;
  if (!app_.audio_ok() && command != 'a' && command != 'l') return false;
  switch (command) {
    case 'b':
    case '4':
    case 'p':
      target_ = command == 'p' ? 0 : (command == '4' ? 4 * 921600 : 921600);
      if (target_) {
        const auto& song = app_.project();
        if (app_.view() != App::View::Arrangement || !song.loop || song.loop_start != 0 ||
            song.loop_end != std::max(song.bar_ticks(), song.round_up_to_bar(song.song_end()))) return false;
        auto audio = app_.platform().audio_info();
        if (!engine.benchmark_ready() || audio.sample_rate != 48000 || audio.block_frames <= 0 ||
            target_ % audio.block_frames) return false;
      }
      engine.limit_next_play(unsigned(uint64_t(target_) * unsigned(engine.sample_rate()) / 48000));
      first_frame_ = played.load();
      first_empty_ = empty.load();
      if (target_) {
        engine.locate(0);
        engine.play();
        app_.invalidate_all();
      } else {
        app_.play_from(0);
      }
      app_.dev_benchmark = command != 'p' && engine.transport_active();
      return engine.transport_active();
    case 'l':
    case 'a':
      app_.set_safe_audio(command == 'a');
      app_.invalidate_all();
      return app_.audio_ok();
    case '+':
    case '-':
      if (app_.inspector_open()) return false;
      app_.step_sound(app_.track(), command == '+' ? 1 : -1, false);
      return true;
    default:
      return false;
  }
}
}
