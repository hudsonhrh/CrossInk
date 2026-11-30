#pragma once

#include <cstdint>
#include <optional>

// The rows just outside the current viewport can warm the finished cache
// while idle. Visible rows already have their badges and need no redraw.
class RecentBadgeWork {
 public:
  static constexpr uint8_t CAPACITY = 32;

  void reset() { pending = 0; }

  void queueNeighbors(const int first, const int visible, const int count) {
    pending = 0;
    if (visible <= 0 || first < 0 || first >= count || count > CAPACITY) return;
    if (first > 0) pending |= uint32_t{1} << (first - 1);
    if (first + visible < count) pending |= uint32_t{1} << (first + visible);
  }

  [[nodiscard]] std::optional<uint8_t> takeNext() {
    if (pending == 0) return std::nullopt;
    const auto slot = static_cast<uint8_t>(__builtin_ctz(pending));
    pending &= pending - 1;
    return slot;
  }

  [[nodiscard]] bool busy() const { return pending != 0; }

 private:
  uint32_t pending = 0;
};
