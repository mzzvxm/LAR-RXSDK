/**
 * @file        tests/unit/apu/mix_test.cpp
 * @brief       The stereo fold and the output limiter with known inputs
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <vector>

#include "apu/mix.h"

namespace {

using rex::f32;
using rex::apu::Limiter;
using rex::apu::MixStereo;
using rex::apu::StereoWeights;

constexpr size_t kPeriod = 256;
constexpr f32 kCeiling = Limiter::kCeiling;

/** A full scale 1 kHz sine at 48 kHz. */
f32 Sine(size_t n) {
  return std::sin(2.0f * std::numbers::pi_v<f32> * 1000.0f * static_cast<f32>(n) / 48000.0f);
}

/** Folds and limits `periods` periods; `source(channel, n)` gives the input. */
template <typename Source>
std::vector<f32> Play(Limiter& limiter, size_t periods, Source source) {
  std::vector<f32> heard;
  std::array<f32, 6 * kPeriod> planar{};
  std::array<f32, 2 * kPeriod> out{};
  for (size_t period = 0; period < periods; ++period) {
    for (size_t channel = 0; channel < 6; ++channel) {
      for (size_t n = 0; n < kPeriod; ++n) {
        planar[channel * kPeriod + n] = source(channel, period * kPeriod + n);
      }
    }
    MixStereo(out.data(), planar.data(), kPeriod, StereoWeights{}, 1.0f);
    limiter.Apply(out.data(), kPeriod, 2);
    heard.insert(heard.end(), out.begin(), out.end());
  }
  return heard;
}

f32 PeakOf(const std::vector<f32>& samples) {
  f32 peak = 0.0f;
  for (f32 sample : samples) {
    peak = std::max(peak, std::fabs(sample));
  }
  return peak;
}

}  // namespace

REX_TEST_CASE("a front channel under the ceiling passes bit for bit", "[apu][mix]") {
  Limiter limiter;
  const auto heard = Play(limiter, 4, [](size_t channel, size_t n) {
    return channel == 0 ? 0.5f * Sine(n) : 0.0f;
  });
  for (size_t n = 0; n < heard.size() / 2; ++n) {
    CHECK(heard[n * 2] == 0.5f * Sine(n));
    CHECK(heard[n * 2 + 1] == 0.0f);
  }
}

REX_TEST_CASE("a full scale sine on one channel keeps its shape", "[apu][mix]") {
  Limiter limiter;
  const auto heard = Play(limiter, 40, [](size_t channel, size_t n) {
    return channel == 0 ? Sine(n) : 0.0f;
  });
  CHECK(PeakOf(heard) <= kCeiling);
  // Once the gain has settled, the output is the sine turned down, with no flat tops.
  for (size_t n = heard.size() / 4; n < heard.size() / 2; ++n) {
    CHECK(std::fabs(heard[n * 2] - kCeiling * Sine(n)) < 0.01f);
  }
}

REX_TEST_CASE("all six channels at full scale stay under the ceiling", "[apu][mix]") {
  Limiter limiter;
  const auto heard = Play(limiter, 20, [](size_t, size_t n) { return Sine(n); });
  CHECK(PeakOf(heard) <= kCeiling);
  CHECK(PeakOf(heard) > 0.99f * kCeiling);
}

REX_TEST_CASE("under the ceiling again, the output is the input bit for bit again", "[apu][mix]") {
  Limiter limiter;
  constexpr f32 kQuiet = 0.25f;
  const auto heard = Play(limiter, 250, [](size_t channel, size_t n) {
    if (channel != 0) return 0.0f;
    return n < 10 ? 2.0f : kQuiet;
  });
  CHECK(heard[heard.size() - 2] == kQuiet);
}

REX_TEST_CASE("silence stays silent", "[apu][mix]") {
  Limiter limiter;
  CHECK(PeakOf(Play(limiter, 4, [](size_t, size_t) { return 0.0f; })) == 0.0f);
}

REX_TEST_CASE("after a step over the ceiling the gain comes back smoothly", "[apu][mix]") {
  Limiter limiter;
  // Ten loud samples on one side, then a quiet level on both.
  constexpr f32 kQuiet = 0.25f;
  const auto heard = Play(limiter, 120, [](size_t channel, size_t n) {
    if (channel > 1) return 0.0f;
    if (n < 10) return channel == 0 ? 2.0f : kQuiet;
    return kQuiet;
  });
  const f32 reduced = kCeiling / 2.0f;
  CHECK(std::fabs(heard[0] - kCeiling) < 1e-6f);
  // The same gain on both sides, so the picture does not move.
  CHECK(std::fabs(heard[1] - kQuiet * reduced) < 1e-6f);
  // The right channel is quiet all along, so it shows the gain: it leaves the last loud sample in small steps.
  f32 previous = heard[2 * 9 + 1];
  for (size_t n = 10; n < heard.size() / 2; ++n) {
    CHECK(heard[n * 2 + 1] >= previous);
    CHECK(heard[n * 2 + 1] - previous < 0.001f);
    previous = heard[n * 2 + 1];
  }
  // About 100 ms later most of the way back, and all of it in the end.
  CHECK(heard[2 * 4800] > kQuiet * (1.0f - (1.0f - reduced) * 0.4f));
  CHECK(std::fabs(previous - kQuiet) < 0.001f);
}
