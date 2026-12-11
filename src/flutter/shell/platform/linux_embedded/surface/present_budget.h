#ifndef FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_PRESENT_BUDGET_H_
#define FLUTTER_SHELL_PLATFORM_LINUX_EMBEDDED_SURFACE_PRESENT_BUDGET_H_

#include <algorithm>
#include <cstdint>

namespace flutter {

constexpr uint64_t kDefaultPresentRefreshNs = 1000000000ULL / 60;
constexpr uint64_t kFixedPresentWaitNs = 8000000;

// Request up to 96% of the latest output period (about 8 ms at 120 Hz).
// This is a soft backpressure timeout, not a Flutter frame deadline.
// Divide first to avoid overflow; cap unusually slow modes at 32 ms.
inline uint64_t PresentWaitTimeout(uint64_t interval) {
  if (!interval) interval = kDefaultPresentRefreshNs;
  constexpr uint64_t kMaxWaitNs = 32000000;
  const uint64_t ceiling = (interval / 25) * 24 + (interval % 25) * 24 / 25;
  return std::min(ceiling, kMaxWaitNs);
}

// A soft two-present budget, scoped to a single swapchain. Only accepted
// present IDs enter this history. Completion of an ID implies progress
// through all earlier IDs on the same swapchain, not physical scanout.
class PresentBudget {
 public:
  uint64_t WaitId() const { return older_ > completed_ ? older_ : 0; }
  void Accepted(uint64_t id) {
    older_ = newest_;
    newest_ = id;
  }
  void Completed(uint64_t id) { completed_ = id; }

 private:
  uint64_t older_ = 0;
  uint64_t newest_ = 0;
  uint64_t completed_ = 0;
};

}  // namespace flutter
#endif
