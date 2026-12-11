#include "app/PresetLoader.h"

#include <algorithm>
#include <cstdio>

namespace twill {

PresetLoader::~PresetLoader() {
  if (thread_.joinable()) thread_.join();
}

void PresetLoader::start(Job job) {
  if (running_) return;
  if (thread_.joinable()) thread_.join();
  job_ = std::move(job);
  result_ = Result();
  result_.path = job_.path;
  done_ = 0;
  total_ = 0;
  finished_ = false;
  running_ = true;
  if (threaded_) thread_ = std::thread([this] { run(); });
  else run();
}

bool PresetLoader::take(Result& out) {
  if (!running_ || !finished_.load()) return false;
  if (thread_.joinable()) thread_.join();
  out = std::move(result_);
  result_ = Result();
  job_.have.clear();
  running_ = false;
  return true;
}

void PresetLoader::wait() {
  if (thread_.joinable()) thread_.join();
}

void PresetLoader::run() {
  Result& r = result_;
  auto finish = [&](const std::string& error) {
    if (!error.empty()) {
      r.error = error;
      r.preset.reset();
      r.samples.clear();
    }
    finished_ = true;
  };
  const auto capacity_error = [&](const std::string& reason) {
    r.capacity_error = true;
    finish(reason);
  };
  std::vector<uint8_t> bytes;
  const auto preset_read = p_.read_file_result(job_.path.c_str(), bytes);
  if (preset_read == Platform::FileRead::TooLarge) return finish("File exceeds the read limit: " + job_.path);
  if (preset_read != Platform::FileRead::Ok) return finish("Can't read " + job_.path);
  auto m = std::make_shared<Multisample>();
  std::string err;
  Platform& p = p_;
  std::string oversized_include;
  const IncludeReader includes = [&](const std::string& path, std::string& text) {
    if (!oversized_include.empty()) return false;
    std::vector<uint8_t> b;
    const auto read = p.read_file_result(path.c_str(), b);
    if (read == Platform::FileRead::TooLarge) oversized_include = path;
    if (read != Platform::FileRead::Ok) return false;
    text.assign(b.begin(), b.end());
    return true;
  };
  const bool read = read_multisample(job_.path, std::string(bytes.begin(), bytes.end()), *m, err, includes);
  if (!oversized_include.empty()) return finish("File exceeds the read limit: " + oversized_include);
  if (!read) return finish(err);
  r.preset = m;
  // Each sample once, though several zones may play it.
  std::vector<std::string> files;
  for (const Zone& z : m->zones)
    if (!r.samples.count(z.sample) && std::find(files.begin(), files.end(), z.sample) == files.end())
      files.push_back(z.sample);
  total_ = int(files.size());
  size_t added = 0;
  for (const std::string& f : files) {
    auto had = job_.have.find(f);
    if (had != job_.have.end()) {
      r.samples[f] = had->second;
    } else {
      std::string why;
      std::shared_ptr<const SampleData> s;
      auto failure = SampleDecodeFailure::Format;
      const auto read = p_.read_file_result(f.c_str(), bytes);
      if (read == Platform::FileRead::TooLarge) return finish("File exceeds the read limit: " + f);
      if (read != Platform::FileRead::Ok) why = "Can't read " + f;
      else {
        SampleDecodeLimits limits;
        limits.working_bytes = p.sample_decode_budget();
        limits.encoded_capacity = bytes.capacity();
        if (limits.working_bytes && job_.budget)
          limits.retained_bytes = job_.budget > added ? job_.budget - added : 1;
        s = decode_sample(bytes.data(), bytes.size(), f.substr(f.find_last_of('/') + 1), why, limits, &failure);
      }
      if (failure == SampleDecodeFailure::Capacity) return capacity_error(why);
      if (s) {
        added += s->bytes();
        r.samples[f] = s;
      } else {
        r.sample_errors[f] = why;
      }
      if (job_.budget && added > job_.budget) {
        char b[160];
        std::snprintf(b, sizeof b, "Too big for this device: its samples need more than the %lu MB left for samples",
                      static_cast<unsigned long>(job_.budget >> 20));
        return capacity_error(b);
      }
    }
    ++done_;
  }
  for (const Zone& z : m->zones) r.missing += r.samples.count(z.sample) ? 0 : 1;
  if (m->zones.empty()) return finish("None of its samples could be read");
  if (r.missing == int(m->zones.size())) {
    const auto reason = r.sample_errors.find(m->zones.front().sample);
    return finish(reason == r.sample_errors.end() ? "None of its samples could be read" : reason->second);
  }
  finish("");
}

}  // namespace twill
