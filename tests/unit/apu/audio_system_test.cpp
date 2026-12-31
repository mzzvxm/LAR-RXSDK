/**
 * @file        tests/unit/apu/audio_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "body_failure.h"
#include "object_app.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/driver_module.h>

#include "apu/mix.h"
#include "apu/android_output.h"
#include "apu/period_buffer.h"
#include "pull_device.h"
#include "temp_folder.h"
#include "ui/ui_harness.h"

namespace {

using Frame = std::array<rex::f32, rex::apu::kAudioFrameSamples>;
using Block = std::vector<rex::f32>;

constexpr rex::u32 kPeriodFrames = rex::apu::kAudioChannelSamples;

struct FakeDevice {
  std::atomic<bool> lost{false};
  std::atomic<bool> stereo_only{false};
  std::atomic<rex::u32> opens{0};
  std::atomic<rex::u32> closes{0};
  std::atomic<rex::u32> wanted{0};
  rex::test::PullDevice pull;
  std::mutex mutex;
  std::vector<Block> blocks;

  void Reset() {
    lost = false;
    stereo_only = false;
    opens = 0;
    closes = 0;
    wanted = 0;
    pull.Close();
    pull.SetPaused(false);
    pull.SetRequest(kPeriodFrames);
    std::lock_guard lock(mutex);
    blocks.clear();
  }

  size_t GetBlockCount() {
    std::lock_guard lock(mutex);
    return blocks.size();
  }

  std::vector<Block> Take() {
    std::lock_guard lock(mutex);
    return std::exchange(blocks, {});
  }
};

FakeDevice g_device;

class FakeDriver final : public rex::apu::IAudioDriver {
 public:
  std::string_view GetName() const override { return "fake"; }
  rex::Result<void> Initialize(rex::IDriverContext&) override { return {}; }
  void Shutdown() override {}
  rex::Result<rex::u32> OpenDevice(rex::u32 wanted, rex::apu::AudioFill fill) override {
    ++g_device.opens;
    g_device.wanted = wanted;
    if (g_device.lost) {
      return rex::Err<rex::u32>(rex::ErrorCategory::kPlatform, "no device");
    }
    const rex::u32 channels = g_device.stereo_only ? 2u : wanted;
    g_device.pull.Open(std::move(fill), channels, [](std::span<const rex::f32> samples) {
      std::lock_guard lock(g_device.mutex);
      g_device.blocks.emplace_back(samples.begin(), samples.end());
    });
    return channels;
  }
  void CloseDevice() override {
    ++g_device.closes;
    g_device.pull.Close();
  }
  bool IsDeviceLost() const override { return g_device.lost; }
};

std::unique_ptr<rex::IDriver> CreateFake() {
  return std::make_unique<FakeDriver>();
}

class FakeProvider final : public rex::Module, public rex::IDriverModule {
 public:
  REX_MODULE_NAME("fake")
  REX_SERVES(rex::IDriverModule)

  std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }

 private:
  static constexpr std::array<rex::DriverRegistration, 1> kDrivers = {
      rex::DriverRegistration{rex::DriverType::kAudio, "fake", {}, &CreateFake}};
};

/** Looks the audio system up when the modules after it have disconnected, with the factory still
 * set. */
class RetireProbe final : public rex::Module {
 public:
  REX_MODULE_NAME("retire_probe")

  void Disconnect() override {
    generation_at_disconnect = rex::detail::GetAppInterfaceGeneration();
    after_retire = REX_INTERFACE(rex::apu::IAudioSystem);
  }

  rex::apu::IAudioSystem* after_retire = nullptr;
  rex::u64 generation_at_disconnect = 0;
};

class AudioApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  explicit AudioApp(std::vector<std::pair<std::string, std::string>> settings)
      : ObjectApp("audio_test"), settings_(std::move(settings)) {}

  std::function<void(rex::apu::IAudioSystem&)> body;
  rex::test::BodyFailure failure;
  bool windowed = false;
  RetireProbe probe;

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  bool Pump() { return RunFrame(); }

  int Finish() {
    const int code = Shutdown();
    failure.Report();
    return code;
  }

 protected:
  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.insert(providers.begin(), &probe);
    providers.push_back(&provider_);
    providers.push_back(&ui_provider_);
  }

  rex::AppSysRequirements GetRequirements() const override {
    rex::AppSysRequirements needs;
    needs.ui = windowed;
    needs.audio = std::ranges::any_of(settings_, [](const auto& setting) {
      return setting.first == "apu.driver" && setting.second != "none";
    });
    return needs;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& registry) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    if (windowed) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "fake"));
    }
    for (const auto& [name, value] : settings_) {
      REX_TRY_VOID(registry.SetText(rex::SettingLayer::kTitle, name, value));
    }
    return rex::Ok();
  }

  rex::Result<void> OnInit() override {
    try {
      if (body) {
        body(GetAudio());
      }
    } catch (...) {
      failure.Capture();
      return rex::Err(rex::ErrorCategory::kRuntime, "the test body threw");
    }
    return rex::Ok();
  }

 private:
  std::vector<std::pair<std::string, std::string>> settings_;
  rex::test::TempFolder folder_{"rex_audio_"};
  FakeProvider provider_;
  rex::test_ui::FakeUIProvider ui_provider_;
};

void Run(std::vector<std::pair<std::string, std::string>> settings,
         std::function<void(rex::apu::IAudioSystem&)> body) {
  g_device.Reset();
  AudioApp app(std::move(settings));
  app.body = std::move(body);
  const bool started = static_cast<bool>(app.Start());
  app.Finish();
  REQUIRE(started);
}

bool WaitFor(const std::function<bool()>& condition, int milliseconds = 3000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < end) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return condition();
}

Frame Constant(rex::f32 value) {
  Frame frame;
  frame.fill(value);
  return frame;
}

class Feeder {
 public:
  Feeder(rex::apu::IAudioSystem& audio, rex::apu::AudioStreamID stream, const Frame& frame,
         rex::u32 depth = 3)
      : thread_([this, &audio, stream, frame, depth] {
          while (!stop_) {
            if (audio.GetStats().queued_frames < depth) {
              [[maybe_unused]] auto submitted = audio.Submit(stream, frame);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }) {}

  ~Feeder() {
    stop_ = true;
    thread_.join();
  }

 private:
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

rex::f32 At(const Block& block, rex::u32 channels, rex::u32 channel, rex::u32 n) {
  return block[n * channels + channel];
}

rex::f32 Peak(const Block& block, rex::u32 channels, rex::u32 channel) {
  rex::f32 peak = 0;
  for (rex::u32 n = 0; n < rex::apu::kAudioChannelSamples; ++n) {
    peak = std::max(peak, std::fabs(At(block, channels, channel, n)));
  }
  return peak;
}

bool Near(rex::f32 value, rex::f32 expected, rex::f32 margin) {
  return std::fabs(value - expected) <= margin;
}

}  // namespace

REX_TEST_CASE("loading cannot grow the reserve and clean playback sheds one step", "[apu]") {
  rex::apu::AudioReserve reserve;
  for (int i = 0; i < 40000; ++i) {
    reserve.Observe(480, false, true);
  }
  CHECK(reserve.frames == 0);
  for (int i = 0; i < 5; ++i) {
    CHECK(reserve.Observe(480, true, true));
    for (int j = 0; j < 200; ++j) reserve.Observe(480, true, false);
  }
  CHECK(reserve.frames == 4800);
  reserve.Observe(480, true, true);
  for (int i = 0; i < 29999; ++i) reserve.Observe(480, true, false);
  for (int i = 0; i < 40000; ++i) reserve.Observe(480, false, false);
  CHECK(reserve.frames == 4800);
  CHECK(reserve.Observe(480, true, false));
  CHECK(reserve.frames == 4096);
  for (int i = 0; i < 120000; ++i) reserve.Observe(480, true, false);
  CHECK(reserve.frames == 0);
}

REX_TEST_CASE("the last reserve step drains without dropping samples", "[apu]") {
  rex::apu::PeriodBuffer buffer;
  buffer.Configure(480, 1, 2048, 1024);
  std::vector<float> samples(1504);
  for (size_t i = 0; i < samples.size(); ++i) samples[i] = static_cast<float>(i);
  buffer.Push(samples, false);
  CHECK(buffer.ShortTarget(480, 0) == 1);
  buffer.Configure(480, 1, 2048, buffer.ShortTarget(480, 0));
  float last = -1;
  for (int i = 0; i < 6000; ++i) {
    std::vector<float> out(480);
    CHECK(!buffer.Pull(out));
    for (float sample : out) {
      CHECK((sample - last > 0.9f && sample - last < 1.1f));
      last = sample;
    }
    if (buffer.Size() <= 256) break;
    for (int j = 0; j < 480; ++j) samples[j] = static_cast<float>(1504 + i * 480 + j);
    buffer.Push(std::span<const float>(samples.data(), 480), false);
  }
  CHECK(buffer.ShortTarget(480, 0) == 0);
}

REX_TEST_CASE("a longer reserve absorbs late audio and grows without throwing the tail away", "[apu]") {
  rex::apu::PeriodBuffer ring;
  Block block(512, 0.25f), output(960);
  ring.Configure(480, 2, 2048);
  REQUIRE(!ring.Buffered());
  ring.Configure(480, 2, 2048, 1024);
  REQUIRE(ring.RefillBlocks() == 4);
  ring.Push(block, false);
  ring.Configure(480, 2, 2048, 4800);
  REQUIRE(ring.Size() == 256);
  REQUIRE(ring.RefillBlocks() == 17);
  while (ring.Size() < 4800) {
    REQUIRE(ring.Fits(256));
    ring.Push(block, false);
  }
  for (int i = 0; i < 9; ++i) {
    REQUIRE(!ring.Pull(output));
  }
  CHECK(output.front() == 0.25f);
  CHECK(ring.RefillBlocks() >= 16);
  ring.Configure(8177, 6, 2048);
  REQUIRE(ring.Size() == 0);
  CHECK(ring.RefillBlocks() == (8177 + 1024) / 256);
}

REX_TEST_CASE("long device periods are fed between pulls", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f), 8);
    REQUIRE(WaitFor([&] { return audio.GetStats().queued_frames >= 6; }));
    for (auto frames : {8192u, 10101u}) {
      g_device.pull.SetRequest(frames);
      (void)g_device.Take();
      REQUIRE(WaitFor([] { return g_device.GetBlockCount() >= 6; }));
      const auto blocks = g_device.Take();
      // Allow the in-flight callback and the initial fill of the device ring.
      for (size_t i = 2; i < blocks.size(); ++i) {
        REQUIRE(blocks[i].size() == frames * audio.GetOutputChannels());
        CHECK(std::ranges::all_of(blocks[i], [](float x) { return x > 0; }));
      }
    }
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("focus ramps once per frame across output blocks", "[apu]") {
  rex::apu::OutputGain gain;
  std::array<float, 480> block;
  block.fill(1.f);
  gain.Apply(block, 2, 0.3f);
  CHECK((block[0] < 1.f && block[0] > 0.99f));
  CHECK(block[0] == block[1]);
  CHECK((block.back() > 0.64f && block.back() < 0.66f));
  block.fill(1.f);
  gain.Apply(block, 2, 0.3f);
  CHECK(block.back() == 0.3f);
  block.fill(1.f);
  gain.Apply(block, 2, 1.f);
  CHECK((block[0] > 0.3f && block[0] < 0.31f));
  block.fill(1.f);
  gain.Apply(block, 1, 0.f);
  CHECK((block[0] > 0.64f && block[0] < 0.66f));
  CHECK(block.back() == 0.f);
  block.fill(1.f);
  gain.Apply(block, 1, 1.f);
  CHECK(block.back() == 1.f);
}

REX_TEST_CASE("Android output follows the route and grows one write per xrun observation", "[apu]") {
  rex::apu::OutputTuning bt(8177);
  CHECK(bt.step == 960);
  CHECK(rex::apu::OutputTuning(10101).step == 960);
  CHECK(rex::apu::OutputTuning(192).step == 192);
  CHECK(bt.NextSize(1920, 16354, 0) == 1920);
  CHECK(bt.NextSize(1920, 16354, 3) == 2880);
  CHECK(bt.NextSize(2880, 16354, 3) == 2880);
  CHECK(bt.NextSize(2880, 3000, 4) == 3000);
  CHECK(bt.NextSize(3000, 3000, -1) == 3000);
  CHECK(bt.LatencyMs(48000, 43200, 50000000, 70000000) == 80);
  CHECK(bt.LatencyMs(48000, 48000, 50000000, 70000000) == -1);
  bt.device = 4;
  CHECK(!bt.RouteChanged(8177, 4, 0));
  CHECK(bt.RouteChanged(192, 4, 0));
  CHECK(bt.RouteChanged(8177, 5, 0));
  CHECK(bt.RouteChanged(8177, 4, 1));
}

REX_TEST_CASE("a drain can consume more than one callback without stopping credits", "[apu]") {
  for (double clock : {0.9995, 1.0005}) {
    for (unsigned stall : {10u, 20u, 30u, 40u}) {
      rex::apu::BurstWindow jitter;
      for (int i = 0; i < 100; ++i) {
        const auto time = static_cast<uint64_t>(i * 10.0 / clock);
        jitter.Add(i < 20 ? time : std::max<uint64_t>(time, 200 + stall), 480);
      }
      CHECK(jitter.GroupReserve(2048) == (stall == 40 ? 864u : 0u));
      CHECK(jitter.GroupReserve(3072) == 0);
    }
  }
  rex::apu::BurstWindow route;
  for (size_t ms = 0; ms < 2000; ms += 10) {
    CHECK(route.Add(ms, 480) <= 2400);
  }
  CHECK(route.Add(2000, 8177) == 8177);
  CHECK(route.Add(2001, 8177) == 16354);
  CHECK(route.Add(2020, 480) == 480);
  CHECK(route.maximum == 16354);

  rex::apu::PeriodBuffer switching;
  switching.Configure(8177, 1, 2048);
  Block tail(16354, 1.0f);
  switching.Push(tail, false);
  switching.Configure(480, 1, 2048, switching.ShortTarget(480, 0));
  CHECK(switching.Fits(256));

  for (double rate : {0.9995, 1.0005}) {
    rex::apu::PeriodBuffer ring;
    rex::apu::BurstWindow bursts;
    Block block(256, 1.0f), out(8177);
    double now = 0, next = 0, last = 0;
    size_t due = 0, refill = 0;
    bool started = false;
    for (size_t drain : {1024u, 7680u, 8177u, 8478u, 10101u, 16384u}) {
      const double until = now + 48000 * 7;
      while (now < until) {
        now += drain / rate;
        while (started && next <= now) {
          if (ring.Fits(256)) {
            if (next > 96000) REQUIRE(next - last <= 512);
            last = next;
            ring.Push(block, false);
            if (refill && ring.Fits(256)) {
              ring.Push(block, false);
              --refill;
            }
          }
          next += 256;
        }
        due += drain;
        while (due >= out.size()) {
          due -= out.size();
          const size_t peak = bursts.Add(static_cast<uint64_t>(now / 48), out.size());
          ring.Configure(out.size(), 1, 2048, 0, peak);
          if (!started) {
            started = true;
            next = now;
          } else {
            const bool silent = ring.Pull(out);
            if (now > 96000) REQUIRE(!silent);
          }
          refill = ring.RefillBlocks();
        }
      }
    }
    CHECK(bursts.maximum >= 2 * out.size());
  }
}

REX_TEST_CASE("device clock drift stays within the mixer reserve", "[apu]") {
  for (size_t period : {8192u, 10101u}) {
    for (double rate : {0.9995, 1.0005}) {
      rex::apu::PeriodBuffer ring;
      for (size_t n : {480u, 1920u, 2048u}) {
        ring.Configure(n, 2, 2048);
        REQUIRE(!ring.Buffered());
      }
      ring.Configure(period, 2, 2048);
      REQUIRE(ring.Buffered());
      Block block(512), out(period * 2);
      double time = ring.Reserve();
      size_t written = 0;
      for (int i = 0; i < 400; ++i) {
        time += period * rate;
        while (written + 256 <= time) {
          REQUIRE(ring.Fits(256));
          for (size_t j = 0; j < 256; ++j) {
            block[j * 2] = float(written + j + 1);
            block[j * 2 + 1] = -block[j * 2];
          }
          ring.Push(block, false);
          written += 256;
        }
        REQUIRE(!ring.Pull(out));
        REQUIRE(ring.Size() > ring.Reserve() - 768);
        REQUIRE(ring.Size() < ring.Reserve() + 768);
        REQUIRE(out.front() == -out[1]);
        REQUIRE(std::abs(out[out.size() - 2] - out[0] - float(period - 1)) < period * .003);
      }
      ring.Push(block, true);
      while (ring.Fits(256)) {
        ring.Push(block, false);
      }
      CHECK(!ring.Pull(out));
      CHECK(ring.Pull(out));
    }
  }
}

REX_TEST_CASE("a stream is credited with no driver", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem& audio) {
    CHECK(audio.GetOutputChannels() == 2);
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    CHECK(WaitFor([&] { return played >= 12; }));
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("mute silences what reaches the device", "[apu]") {
  Run({{"apu.driver", "fake"}, {"apu.mute", "true"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 12; }));
    const auto blocks = g_device.Take();
    for (size_t i = 2; i < blocks.size(); ++i) {
      for (rex::f32 sample : blocks[i]) {
        CHECK(sample == 0.0f);
      }
    }
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("gain and the surround levels scale what reaches the device", "[apu]") {
  Run({{"apu.driver", "fake"},
       {"apu.gain", "0.5"},
       {"apu.center", "0.5"},
       {"apu.lfe", "0"},
       {"apu.surround", "2"}},
      [](rex::apu::IAudioSystem& audio) {
        auto stream = audio.OpenStream([] {});
        REQUIRE(stream);
        Feeder feeder(audio, *stream, Constant(0.2f));
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
        const auto blocks = g_device.Take();
        bool found = false;
        for (size_t i = blocks.size() / 2; i < blocks.size(); ++i) {
          const Block& block = blocks[i];
          if (Peak(block, 6, 0) < 0.099f) {
            continue;
          }
          CHECK(Near(At(block, 6, 0, 100), 0.1f, 1e-4f));
          CHECK(Near(At(block, 6, 1, 100), 0.1f, 1e-4f));
          CHECK(Near(At(block, 6, 2, 100), 0.05f, 1e-4f));
          CHECK(Near(At(block, 6, 3, 100), 0.0f, 1e-6f));
          CHECK(Near(At(block, 6, 4, 100), 0.2f, 1e-4f));
          CHECK(Near(At(block, 6, 5, 100), 0.2f, 1e-4f));
          found = true;
          break;
        }
        CHECK(found);
        audio.CloseStream(*stream);
      });
}

REX_TEST_CASE("a stereo device gets a folded mix", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "fake"}});
  g_device.stereo_only = true;
  app.body = [](rex::apu::IAudioSystem& audio) {
    CHECK(audio.GetOutputChannels() == 2);
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.2f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
    const auto blocks = g_device.Take();
    bool found = false;
    for (size_t i = blocks.size() / 2; i < blocks.size(); ++i) {
      if (Peak(blocks[i], 2, 0) < 0.2f) {
        continue;
      }
      const rex::f32 expected = 0.2f * 2.41421356f;
      CHECK(Near(At(blocks[i], 2, 0, 100), expected, 1e-3f));
      CHECK(Near(At(blocks[i], 2, 1, 100), expected, 1e-3f));
      found = true;
      break;
    }
    CHECK(found);
    audio.CloseStream(*stream);
  };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("an overload reaches the device at the ceiling, not cut off", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "fake"}});
  g_device.stereo_only = true;
  app.body = [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.8f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
    bool found = false;
    for (const auto& block : g_device.Take()) {
      CHECK(Peak(block, 2, 0) <= rex::apu::Limiter::kCeiling);
      found = found || Near(At(block, 2, 0, 100), rex::apu::Limiter::kCeiling, 1e-4f);
    }
    CHECK(found);
    audio.CloseStream(*stream);
  };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("an overload turns all six channels of a surround device down", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.95f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
    bool found = false;
    for (const auto& block : g_device.Take()) {
      for (rex::u32 channel = 0; channel < 6; ++channel) {
        CHECK(Peak(block, 6, channel) <= rex::apu::Limiter::kCeiling);
      }
      if (!Near(At(block, 6, 0, 100), rex::apu::Limiter::kCeiling, 1e-4f)) {
        continue;
      }
      for (rex::u32 channel = 1; channel < 6; ++channel) {
        CHECK(Near(At(block, 6, channel, 100), rex::apu::Limiter::kCeiling, 1e-4f));
      }
      found = true;
    }
    CHECK(found);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("force_stereo folds the mix for a device that takes six channels", "[apu]") {
  Run({{"apu.driver", "fake"}, {"apu.force_stereo", "true"}}, [](rex::apu::IAudioSystem& audio) {
    CHECK(g_device.wanted == 2);
    CHECK(audio.GetOutputChannels() == 2);
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.2f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
    const auto blocks = g_device.Take();
    bool found = false;
    for (size_t i = blocks.size() / 2; i < blocks.size(); ++i) {
      REQUIRE(blocks[i].size() == static_cast<size_t>(2) * kPeriodFrames);
      if (Peak(blocks[i], 2, 0) < 0.2f) {
        continue;
      }
      const rex::f32 expected = 0.2f * 2.41421356f;
      CHECK(Near(At(blocks[i], 2, 0, 100), expected, 1e-3f));
      CHECK(Near(At(blocks[i], 2, 1, 100), expected, 1e-3f));
      found = true;
      break;
    }
    CHECK(found);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("mute ramps over one period and never steps", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([&audio, played = 0]() mutable {
      if (++played == 2) {
        [[maybe_unused]] auto muted = audio.GetSettings().mute.Set(true);
      }
    });
    REQUIRE(stream);
    for (rex::u32 i = 0; i < 4; ++i) {
      REQUIRE(audio.Submit(*stream, Constant(0.25f)));
    }
    std::vector<Block> blocks;
    size_t ramp = 0;
    REQUIRE(WaitFor([&] {
      std::ranges::move(g_device.Take(), std::back_inserter(blocks));
      const auto found = std::ranges::find_if(blocks, [](const Block& block) {
        return Peak(block, 6, 0) > 0.0f && At(block, 6, 0, 0) < 0.2495f;
      });
      ramp = static_cast<size_t>(found - blocks.begin());
      return ramp + 2 < blocks.size();
    }));
    const Block& block = blocks[ramp];
    const rex::f32 step = 0.25f / static_cast<rex::f32>(rex::apu::kAudioChannelSamples);
    CHECK(Near(At(block, 6, 0, 0), 0.25f - step, 1e-4f));
    for (rex::u32 n = 1; n < rex::apu::kAudioChannelSamples; ++n) {
      const rex::f32 delta = At(block, 6, 0, n - 1) - At(block, 6, 0, n);
      CHECK(delta >= -1e-6f);
      CHECK(delta <= step * 1.01f);
    }
    CHECK(Near(At(block, 6, 0, rex::apu::kAudioChannelSamples - 1), 0.0f, 1e-6f));
    for (size_t i = ramp + 1; i < blocks.size(); ++i) {
      CHECK(Peak(blocks[i], 6, 0) == 0.0f);
    }
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("an unfocused window mutes only when asked", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "fake"}, {"apu.mute_unfocused", "true"}});
  app.windowed = true;
  static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
  REQUIRE(app.Start());
  rex::apu::IAudioSystem& audio = app.GetAudio();
  auto stream = audio.OpenStream([] {});
  REQUIRE(stream);
  {
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 20; }));

    rex::test_ui::DeliverFocus(false);
    app.Pump();
    rex::u64 underruns = audio.GetStats().underruns;
    (void)g_device.Take();
    CHECK(WaitFor([&] {
      bool silent = false;
      for (const Block& block : g_device.Take()) {
        silent = silent || Peak(block, 6, 0) == 0.0f;
      }
      // A late feeder gives silent blocks too, which count as underruns.
      const rex::u64 previous_underruns = std::exchange(underruns, audio.GetStats().underruns);
      return silent && underruns == previous_underruns;
    }));

    rex::test_ui::DeliverFocus(true);
    app.Pump();
    bool full_level = false;
    CHECK(WaitFor([&] {
      for (const Block& block : g_device.Take()) {
        full_level = full_level || Near(Peak(block, 6, 0), 0.25f, 1e-4f);
      }
      return full_level;
    }));
  }
  audio.CloseStream(*stream);
  app.Finish();
}

REX_TEST_CASE("lost device keeps crediting", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    CHECK(audio.GetOutputChannels() == 6);
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return played >= 10; }));

    g_device.lost = true;
    REQUIRE(WaitFor([&] { return g_device.closes >= 1; }));
    CHECK(WaitFor([&] { return audio.GetOutputChannels() == 2; }));
    const int before = played;
    CHECK(WaitFor([&] { return played >= before + 20; }));

    g_device.lost = false;
    CHECK(WaitFor([&] { return audio.GetOutputChannels() == 6; }, 4000));
    (void)g_device.Take();
    CHECK(WaitFor([&] { return g_device.GetBlockCount() >= 5; }));
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("not finite silences at once", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 3; }));
    (void)g_device.Take();

    Frame bad = Constant(0.25f);
    bad[700] = std::nanf("");
    REQUIRE(audio.Submit(*stream, bad));
    REQUIRE(WaitFor([&] { return played >= 1; }));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 5; }));
    for (const Block& block : g_device.Take()) {
      for (rex::f32 sample : block) {
        REQUIRE(std::isfinite(sample));
        CHECK(sample == 0.0f);
      }
    }

    Frame infinite = Constant(0.25f);
    infinite[3] = INFINITY;
    REQUIRE(audio.Submit(*stream, infinite));
    REQUIRE(WaitFor([&] { return played >= 2; }));
    REQUIRE(audio.Submit(*stream, Constant(0.25f)));
    REQUIRE(WaitFor([&] { return played >= 3; }));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 6; }));
    bool audible = false;
    for (const Block& block : g_device.Take()) {
      for (rex::f32 sample : block) {
        REQUIRE(std::isfinite(sample));
      }
      audible = audible || Peak(block, 6, 0) > 0.2f;
    }
    CHECK(audible);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("peak guard after two periods", "[apu]") {
  Run({{"apu.driver", "fake"}, {"apu.peak_limit", "0.5"}, {"apu.max_queued_frames", "16"}},
      [](rex::apu::IAudioSystem& audio) {
        std::atomic<int> played{0};
        auto stream = audio.OpenStream([&played] { ++played; });
        REQUIRE(stream);
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 3; }));
        (void)g_device.Take();

        for (int i = 0; i < 8; ++i) {
          REQUIRE(audio.Submit(*stream, Constant(0.8f)));
        }
        for (int i = 0; i < 8; ++i) {
          REQUIRE(audio.Submit(*stream, Constant(0.25f)));
        }
        REQUIRE(WaitFor([&] { return played >= 16; }));
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 20; }));
        const auto blocks = g_device.Take();

        size_t k = 0;
        while (k < blocks.size() && Peak(blocks[k], 6, 0) < 0.5f) {
          ++k;
        }
        REQUIRE(k + 7 < blocks.size());
        CHECK(Peak(blocks[k], 6, 0) >= 0.79f);
        CHECK(At(blocks[k + 1], 6, 0, 0) > 0.7f);
        CHECK(Near(At(blocks[k + 1], 6, 0, rex::apu::kAudioChannelSamples - 1), 0.0f, 0.01f));
        for (size_t i = k + 2; i < k + 8; ++i) {
          CHECK(Peak(blocks[i], 6, 0) == 0.0f);
        }
        size_t q = k + 8;
        while (q < blocks.size() && Peak(blocks[q], 6, 0) == 0.0f) {
          ++q;
        }
        REQUIRE(q + 1 < blocks.size());
        CHECK(At(blocks[q], 6, 0, 0) < 0.01f);
        CHECK(Near(At(blocks[q], 6, 0, rex::apu::kAudioChannelSamples - 1), 0.25f, 0.01f));
        CHECK(Near(Peak(blocks[q + 1], 6, 0), 0.25f, 1e-4f));
        audio.CloseStream(*stream);
      });
}

REX_TEST_CASE("a single frame over the limit passes the guard", "[apu]") {
  rex::apu::StreamGuard guard;
  Frame loud;
  loud.fill(0.9f);
  guard.Apply(loud, 0.5);
  for (rex::f32 sample : loud) {
    REQUIRE(sample == 0.9f);
  }
}

REX_TEST_CASE("two frames in a row over the limit silence the guard", "[apu]") {
  rex::apu::StreamGuard guard;
  Frame first;
  first.fill(0.9f);
  guard.Apply(first, 0.5);
  Frame second;
  second.fill(0.9f);
  guard.Apply(second, 0.5);
  CHECK(second.front() == 0.9f);
  CHECK(second.back() < 0.01f);
  Frame third;
  third.fill(0.9f);
  guard.Apply(third, 0.5);
  for (rex::f32 sample : third) {
    REQUIRE(sample == 0.0f);
  }
}

REX_TEST_CASE("the guard recovers when a frame comes back under the limit", "[apu]") {
  rex::apu::StreamGuard guard;
  for (int i = 0; i < 3; ++i) {
    Frame loud;
    loud.fill(0.9f);
    guard.Apply(loud, 0.5);
  }
  Frame quiet;
  quiet.fill(0.25f);
  guard.Apply(quiet, 0.5);
  CHECK(quiet.front() == 0.0f);
  CHECK(Near(quiet[rex::apu::kAudioChannelSamples - 1], 0.25f, 0.01f));
  Frame next;
  next.fill(0.25f);
  guard.Apply(next, 0.5);
  for (rex::f32 sample : next) {
    REQUIRE(sample == 0.25f);
  }
}

REX_TEST_CASE("the guard ramps the gain across a frame", "[apu]") {
  rex::apu::StreamGuard guard;
  for (int i = 0; i < 2; ++i) {
    Frame loud;
    loud.fill(0.9f);
    guard.Apply(loud, 0.5);
    if (i == 1) {
      for (rex::u32 n = 1; n < rex::apu::kAudioChannelSamples; ++n) {
        REQUIRE(loud[n] < loud[n - 1]);
      }
    }
  }
}

REX_TEST_CASE("speaker channels known before launch", "[apu]") {
  Run({{"apu.driver", "fake"}},
      [](rex::apu::IAudioSystem& audio) { CHECK(audio.GetOutputChannels() == 6); });
  g_device.Reset();
  g_device.stereo_only = true;
  AudioApp app({{"apu.driver", "fake"}});
  app.body = [](rex::apu::IAudioSystem& audio) { CHECK(audio.GetOutputChannels() == 2); };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("API serves the audio system only while the app runs", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "none"}});
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == nullptr);
  REQUIRE(app.Start());
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == &app.GetAudio());
  app.Finish();
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == nullptr);
}

REX_TEST_CASE("API serves no audio system after its module disconnects", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "none"}});
  REQUIRE(app.Start());
  const rex::u64 generation = rex::detail::GetAppInterfaceGeneration();
  rex::apu::IAudioSystem* first = REX_INTERFACE(rex::apu::IAudioSystem);
  CHECK(first == &app.GetAudio());
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == first);
  app.Finish();
  CHECK(app.probe.after_retire == nullptr);
  CHECK(app.probe.generation_at_disconnect > generation);
}

REX_TEST_CASE("an idle new stream does not start the reserve clock", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    g_device.pull.SetRequest(480);
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    (void)g_device.Take();
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 8; }));
    g_device.pull.SetPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    for (int i = 0; i < 6; ++i) {
      REQUIRE(audio.Submit(*stream, Constant(0.1f)));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(audio.GetStats().queued_frames == 6);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("the device gets exactly the samples it asks for", "[apu]") {
  Run({{"apu.driver", "fake"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    g_device.pull.SetPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    (void)g_device.Take();
    g_device.pull.SetRequest(480);
    for (rex::u32 i = 0; i < 6; ++i) {
      REQUIRE(audio.Submit(*stream, Constant(0.1f * static_cast<rex::f32>(i + 1))));
    }
    g_device.pull.SetPaused(false);
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 4; }));
    const auto blocks = g_device.Take();
    std::vector<rex::f32> first;
    for (const Block& block : blocks) {
      CHECK(block.size() == static_cast<size_t>(480) * 6);
      for (rex::u32 n = 0; n < 480; ++n) {
        first.push_back(At(block, 6, 0, n));
      }
    }
    for (rex::u32 i = 0; i < 6; ++i) {
      for (rex::u32 n = 0; n < kPeriodFrames; ++n) {
        CHECK(Near(first[i * kPeriodFrames + n], 0.1f * static_cast<rex::f32>(i + 1), 1e-5f));
      }
    }
    CHECK(first[static_cast<size_t>(6) * kPeriodFrames] == 0.0f);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("streams are limited and queues are bounded", "[apu]") {
  Run({{"apu.driver", "none"}, {"apu.max_queued_frames", "4"}}, [](rex::apu::IAudioSystem& audio) {
    std::vector<rex::apu::AudioStreamID> streams;
    for (rex::u32 i = 0; i < rex::apu::IAudioSystem::kMaxStreams; ++i) {
      auto stream = audio.OpenStream([] {});
      REQUIRE(stream);
      streams.push_back(*stream);
    }
    CHECK_FALSE(audio.OpenStream([] {}));
    CHECK(audio.GetStats().open_streams == rex::apu::IAudioSystem::kMaxStreams);

    int refused = 0;
    for (int i = 0; i < 20; ++i) {
      if (!audio.Submit(streams[0], Constant(0.1f))) {
        ++refused;
      }
    }
    CHECK(refused > 0);

    audio.CloseStream(streams[0]);
    CHECK_FALSE(audio.Submit(streams[0], Constant(0.1f)));
    CHECK(audio.OpenStream([] {}));
    CHECK_FALSE(audio.Submit(rex::apu::AudioStreamID(99), Constant(0.1f)));
  });
}

REX_TEST_CASE("a closed stream gets no further callbacks", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem& audio) {
    std::atomic<int> played{0};
    int after = 0;
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    {
      Feeder feeder(audio, *stream, Constant(0.1f));
      REQUIRE(WaitFor([&] { return played >= 3; }));
      audio.CloseStream(*stream);
      after = played;
    }
    CHECK(played == after);
  });
}

REX_TEST_CASE("the driver setting is frozen and the gain setting is not", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem&) {
    CHECK(REX_SETTINGS().Find("apu.driver").value()->IsFrozen());
    CHECK_FALSE(REX_SETTINGS().Find("apu.gain").value()->IsFrozen());
  });
}
