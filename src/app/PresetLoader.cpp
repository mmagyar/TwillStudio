#include "app/PresetLoader.h"

#include <algorithm>
#include <cstdio>
#include <new>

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

void PresetLoader::run()
#ifdef __cpp_exceptions
try
#endif
{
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
  Platform& p = p_;
  const auto read_preset_text = [&p](const std::string& path, std::string& text) {
    std::vector<uint8_t> bytes;
    const auto read = p.read_file_result(path.c_str(), bytes);
    if (read != Platform::FileRead::Ok) return read;
    const size_t available = p.sample_decode_budget();
    if (available && bytes.size() >= available) return Platform::FileRead::TooLarge;
    text.assign(bytes.begin(), bytes.end());
    return Platform::FileRead::Ok;
  };
  auto m = std::make_shared<Multisample>();
  std::string err;
  std::string oversized_include;
  const IncludeReader includes = [&](const std::string& path, std::string& text) {
    if (!oversized_include.empty()) return false;
    const auto read = read_preset_text(path, text);
    if (read == Platform::FileRead::TooLarge) oversized_include = path;
    return read == Platform::FileRead::Ok;
  };
  {
    std::string source;
    const auto preset_read = read_preset_text(job_.path, source);
    if (preset_read == Platform::FileRead::TooLarge) return capacity_error("File exceeds the read limit: " + job_.path);
    if (preset_read != Platform::FileRead::Ok) return finish("Can't read " + job_.path);
    const bool read = read_multisample(job_.path, source, *m, err, includes);
    if (!oversized_include.empty()) return capacity_error("File exceeds the read limit: " + oversized_include);
    if (!read) return finish(err);
  }
  std::vector<uint8_t> bytes;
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
      if (read == Platform::FileRead::TooLarge) return capacity_error("File exceeds the read limit: " + f);
      if (read != Platform::FileRead::Ok) why = "Can't read " + f;
      else {
        auto limits = SampleDecodeLimits::from_free_memory(p.sample_decode_budget(), bytes.capacity());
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
#ifdef __cpp_exceptions
catch (const std::bad_alloc&) {
  result_.preset.reset();
  result_.samples.clear();
  result_.sample_errors.clear();
  result_.capacity_error = true;
  result_.error = "Out of memory";
  finished_ = true;
}
#endif

}  // namespace twill
