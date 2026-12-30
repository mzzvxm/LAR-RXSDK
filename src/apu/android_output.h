#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>

#ifdef __ANDROID__
#include <rex/platform.h>
#endif

namespace rex::apu {

// The legacy Bluetooth burst can be half a second of track capacity.
// Use the smaller speaker burst when available and never mix more than
// 20 ms at once. Android may clamp the requested track size.
struct OutputTuning {
  explicit OutputTuning(int burst) : step(burst > 0 ? std::min(burst, 960) : 960), initial_burst(burst) {}

  int NextSize(int current, int capacity, int xruns) {
    if (xruns < 0 || xruns <= last_xruns) return current;
    last_xruns = xruns;
    return std::min(capacity, current + step);
  }

  // Extrapolate the presentation timestamp to the end of the submitted
  // audio, using the same monotonic clock for both times.
  static int LatencyMs(int64_t written, int64_t presented, int64_t stamp, int64_t now) {
    const double ms = (written - presented) / 48.0 + (stamp - now) / 1e6;
    return ms < 0 || ms > 10000 ? -1 : static_cast<int>(ms + 0.5);
  }

  bool RouteChanged(int burst, int id, unsigned generation) const {
    return (device && id && id != device) || burst != initial_burst || generation != route;
  }

  const int step;
  int initial_burst = 0, device = 0;
  unsigned route = 0;
  int last_xruns = 0;
};

#ifdef __ANDROID__
struct AndroidOutput {
  std::atomic<int> latency_ms{-1};
  std::atomic<unsigned> route{0};
  std::atomic<bool> active{true};
};

REX_APU_API AndroidOutput& Output();
#endif

}  // namespace rex::apu
