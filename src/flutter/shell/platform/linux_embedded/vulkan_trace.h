#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VULKAN_TRACE_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_VULKAN_TRACE_H_

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#ifdef USE_VULKAN
#include "runtime_options.h"
#endif

namespace flutter {
namespace vulkan_trace {
// All host timestamps use the Linux steady/monotonic clock. Events are
// buffered, not printed on the raster thread. A full buffer drops new events
// and reports the count at normal process exit.
inline const char* Path() {
  static const char* path = std::getenv("SONY_VULKAN_TRACE");
  return path;
}
inline bool Enabled() {
#ifdef USE_VULKAN
  if (!VulkanRendererSelected()) return false;
#endif
  return Path() && *Path();
}
inline uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}
struct Event {
  uint64_t mono_ns, thread, frame, a, b, c, d;
  const char* name;
};
class Buffer {
 public:
  static constexpr size_t kCapacity = 262144;
  Buffer() { events_.reserve(kCapacity); }
  void Add(Event event) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.size() == kCapacity) { ++dropped_; return; }
    events_.push_back(event);
  }
  ~Buffer() {
    FILE* file = std::fopen(Path(), "w");
    if (!file) { std::perror("SONY_VULKAN_TRACE"); return; }
    std::fputs("mono_ns,thread,frame,event,a,b,c,d\n", file);
    for (const auto& e : events_) {
      std::fprintf(file, "%llu,%llu,%llu,%s,%llu,%llu,%llu,%lld\n",
          U(e.mono_ns), U(e.thread), U(e.frame), e.name,
          U(e.a), U(e.b), U(e.c), static_cast<long long>(e.d));
    }
    std::fprintf(file, "0,0,0,trace_dropped,%llu,0,0,0\n", U(dropped_));
    std::fclose(file);
  }
 private:
  static unsigned long long U(uint64_t n) { return n; }
  std::mutex mutex_;
  std::vector<Event> events_;
  uint64_t dropped_ = 0;
};
inline void Record(const char* name, uint64_t frame = 0, uint64_t a = 0,
                   uint64_t b = 0, uint64_t c = 0, uint64_t d = 0) {
  if (!Enabled()) return;
  static Buffer buffer;
  static thread_local const uint64_t thread =
      std::hash<std::thread::id>{}(std::this_thread::get_id());
  buffer.Add({Now(), thread, frame, a, b, c, d, name});
}
}  // namespace vulkan_trace
}  // namespace flutter
#endif
