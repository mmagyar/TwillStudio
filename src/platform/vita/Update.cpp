#include "platform/vita/Update.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <psp2/appmgr.h>
#include <sodium/crypto_hash_sha256.h>
#include <sodium/crypto_sign_ed25519.h>
#include <sodium/utils.h>
#include "platform/vita/Storage.h"

namespace twill::dev {
namespace {
constexpr char active[] = "ux0:/data/TwillDev/active.release";
constexpr char next[] = "ux0:/data/TwillDev/next.release";
constexpr unsigned header = 116;
constexpr unsigned limit = 8 * 1024 * 1024;
using Byte = unsigned char;

unsigned word(const Byte* src) {
  unsigned n;
  std::memcpy(&n, src, 4);
  return n;
}

const char* slot(unsigned version) {
  return version & 1 ? "app0:/twill-a.self" : "app0:/twill-b.self";
}

bool read_exact(const char* path, Byte* data, unsigned size) {
  FILE* f = std::fopen(path, "rb");
  if (!f) return false;
  bool ok = std::fread(data, 1, size, f) == size && std::fgetc(f) == EOF && !std::ferror(f);
  std::fclose(f);
  return ok;
}

bool trusted(const Byte* m) {
  Byte key[32];
  return !std::memcmp(m, "TWLD00001-v1", 12) && word(m + 12) && word(m + 16) >= 4096 &&
         word(m + 16) <= limit && read_exact("app0:/update.pub", key, sizeof key) &&
         !crypto_sign_ed25519_verify_detached(m + 52, m, 52, key);
}

bool matches(const Byte* m) {
  FILE* file = std::fopen(slot(word(m + 12)), "rb");
  if (!file) return false;
  Byte buffer[8192], digest[32];
  crypto_hash_sha256_state hash;
  crypto_hash_sha256_init(&hash);
  unsigned total = 0;
  while (total <= limit) {
    auto n = std::fread(buffer, 1, sizeof buffer, file);
    if (!n) break;
    total += n;
    crypto_hash_sha256_update(&hash, buffer, n);
  }
  bool ok = total == word(m + 16) && std::feof(file) && !std::ferror(file);
  std::fclose(file);
  crypto_hash_sha256_final(&hash, digest);
  return ok && !sodium_memcmp(digest, m + 20, 32);
}

bool receipt(const char* path, const Byte* m) {
  return vita::write_saved_file(path, {m, m + header});
}

void run(const Byte* m) {
  sceAppMgrLoadExec(slot(word(m + 12)), nullptr, nullptr);
}
}

unsigned build() { return TWILL_DEV_BUILD; }

void boot_update() {
  if (build()) return;
  Byte m[header];
  if (read_exact(active, m, header) && trusted(m) && matches(m) && receipt(next, m) &&
      vita::remove_saved_file(active)) run(m);
}

bool confirm_update() {
  if (!build()) return true;
  Byte m[header];
  return read_exact(next, m, header) && word(m + 12) == build() && trusted(m) && matches(m) &&
         receipt(active, m);
}

void Update::cancel() {
  bytes_.reset();
  received_ = size_ = 0;
  status_ = 0;
}

bool Update::fail(int reason) {
  cancel();
  status_ = reason;
  return false;
}

bool Update::receive(const Byte* body, unsigned count) {
  if (count < 5 || count > 1204) return fail(-1);
  unsigned offset = word(body);
  const Byte* data = body + 4;
  count -= 4;
  if (!offset) {
    if (count != header || !trusted(data)) return fail(-2);
    unsigned version = word(data + 12);
    if (version <= build() || (build() && ((version ^ build()) & 1) == 0)) return fail(-3);
    if (bytes_ && !std::memcmp(data, manifest_, header)) return true;
    cancel();
    std::memcpy(manifest_, data, header);
    size_ = word(data + 16);
    bytes_.reset(new (std::nothrow) Byte[size_]);
    if (!bytes_) return fail(-4);
    received_ = header;
    return true;
  }
  if (!bytes_) return fail(-5);
  if (offset != received_) return true;
  if (count > size_ - (received_ - header)) return fail(-6);
  std::memcpy(bytes_.get() + received_ - header, data, count);
  received_ += count;
  if (received_ != size_ + header) return true;
  Byte digest[32];
  crypto_hash_sha256(digest, bytes_.get(), size_);
  if (sodium_memcmp(digest, manifest_ + 20, 32)) return fail(-7);
  unsigned version = word(manifest_ + 12);
  const char* path = version & 1 ? "ux0:/app/TWLD00001/twill-a.self" : "ux0:/app/TWLD00001/twill-b.self";
  FILE* f = std::fopen(path, "wb");
  if (!f) return fail(-8);
  bool ok = std::fwrite(bytes_.get(), 1, size_, f) == size_;
  if (std::fclose(f) || !ok || !matches(manifest_)) return fail(-9);
  if (!receipt(next, manifest_)) return fail(-10);
  bytes_.reset();
  status_ = 1;
  return true;
}

void Update::launch() {
  if (!ready()) return;
  if (trusted(manifest_) && matches(manifest_)) run(manifest_);
  fail(-11);
}
}
