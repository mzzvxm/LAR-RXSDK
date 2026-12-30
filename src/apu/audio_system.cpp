#include "apu/audio_system.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include <rex/apu/audio_driver.h>
#include <rex/logging/log_category.h>
#include <rex/utility.h>

#ifdef __ANDROID__
#include <jni.h>
#include "apu/android_output.h"
#endif

#include "apu/mix.h"
#include "apu/period_buffer.h"

namespace rex::apu {

#ifdef __ANDROID__
AndroidOutput& Output() {
  static AndroidOutput output;
  return output;
}

extern "C" JNIEXPORT void JNICALL Java_com_rexglue_AudioOutput_routeChanged(JNIEnv*, jclass) {
  ++Output().route;
}

extern "C" JNIEXPORT void JNICALL Java_com_rexglue_AudioOutput_active(JNIEnv*, jclass, jboolean active) {
  Output().active = active == JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL Java_com_rexglue_AudioOutput_level(JNIEnv*, jclass, jfloat level) {
  Output().level = std::clamp(level, 0.f, 1.f);
}
#endif

namespace {

using Clock = std::chrono::steady_clock;

constexpr auto kPeriod = std::chrono::nanoseconds(1'000'000'000LL * rex::apu::kAudioChannelSamples /
                                                  rex::apu::kAudioSampleRate);
constexpr u32 kReopenPeriods = 188;
constexpr auto kDeviceWatch = std::chrono::milliseconds(20);

struct QueuedFrame {
  std::array<f32, rex::apu::kAudioFrameSamples> samples;
  Clock::time_point submitted;
};

struct Slot {
  bool open = false;
  bool received = false;
  u32 generation = 0;
  std::deque<QueuedFrame> queue;
  MoveOnlyFunction<void()> on_frame_played;
};

struct MixSlot {
  u32 generation = 0;
  StreamGuard guard;
};

}  // namespace

struct AudioSystem::State {
  rex::apu::IAudioDriver* driver = nullptr;
  std::atomic<bool> focused{true};

  mutable std::mutex mutex;
  std::array<Slot, kMaxStreams> slots;
  u32 next_generation = 1;

  std::thread thread;
  std::mutex wake_mutex;
  std::condition_variable wake;
  bool stop = false;

  std::atomic<u32> channels{2};
  std::atomic<u64> underruns{0};
  std::atomic<u32> latency_us{0};

  std::mutex mix_mutex;
  std::array<f32, rex::apu::kAudioFrameSamples> planar{};
  std::array<f32, rex::apu::kAudioFrameSamples> out{};
  u32 out_samples = 0;
  u32 out_pos = 0;
  u32 out_channels = 0;
  PeriodBuffer ring;
  size_t refill = 0;
  AudioReserve reserve;
  BurstWindow bursts;
  bool start_clock = false;
  bool pad = false;
  Clock::time_point report;
  u32 periods = 0, silence = 0;
  size_t logged_period = 0;
  MoveOnlyFunction<void(u32)> mix_period;

  std::array<MixSlot, kMaxStreams> mix_slots;
  f32 master_applied = 1.0f;
  Limiter limiter;
  bool device_open = false;
  bool reopen_failed = false;
  u32 reopen_wait = 0;
  u64 latency_sum_us = 0;
  u64 latency_count = 0;
  Clock::time_point latency_window = Clock::now();
};

rex::apu::AudioSettings::AudioSettings() : SettingOwner("apu") {}

AudioSystem::AudioSystem() : state_(std::make_unique<State>()) {}

AudioSystem::~AudioSystem() {
  Stop();
}

void AudioSystem::SetFocused(bool focused) {
  state_->focused = focused;
}

Result<rex::apu::AudioStreamID> AudioSystem::OpenStream(MoveOnlyFunction<void()> on_frame_played) {
  std::lock_guard lock(state_->mutex);
  for (u32 i = 0; i < kMaxStreams; ++i) {
    Slot& slot = state_->slots[i];
    if (slot.open) {
      continue;
    }
    slot.open = true;
    slot.received = false;
    slot.generation = state_->next_generation++;
    slot.queue.clear();
    slot.on_frame_played = std::move(on_frame_played);
    return rex::apu::AudioStreamID(i + 1);
  }
  return Err<rex::apu::AudioStreamID>(ErrorCategory::kRuntime, "all audio streams are open");
}

void AudioSystem::CloseStream(rex::apu::AudioStreamID stream) {
  const u32 index = static_cast<u32>(stream);
  if (index == 0 || index > kMaxStreams) {
    return;
  }
  std::lock_guard lock(state_->mutex);
  Slot& slot = state_->slots[index - 1];
  slot.open = false;
  slot.queue.clear();
  slot.on_frame_played = nullptr;
}

Result<void> AudioSystem::Submit(rex::apu::AudioStreamID stream, rex::apu::AudioFrame frame) {
  const u32 index = static_cast<u32>(stream);
  if (index == 0 || index > kMaxStreams) {
    return Err(ErrorCategory::kNotFound, "unknown audio stream");
  }
  std::lock_guard lock(state_->mutex);
  Slot& slot = state_->slots[index - 1];
  if (!slot.open) {
    return Err(ErrorCategory::kNotFound, "unknown audio stream");
  }
  if (slot.queue.size() >= settings_.max_queued_frames.Get()) {
    return Err(ErrorCategory::kRuntime, "audio stream queue is full");
  }
  QueuedFrame queued;
  std::ranges::copy(frame, queued.samples.begin());
  queued.submitted = Clock::now();
  slot.queue.push_back(queued);
  slot.received = true;
  return Ok();
}

u32 AudioSystem::GetOutputChannels() const {
  return state_->channels.load();
}

rex::apu::AudioStats AudioSystem::GetStats() const {
  rex::apu::AudioStats stats;
  {
    std::lock_guard lock(state_->mutex);
    for (const Slot& slot : state_->slots) {
      if (!slot.open) {
        continue;
      }
      ++stats.open_streams;
      stats.queued_frames += static_cast<u32>(slot.queue.size());
    }
  }
  stats.underruns = state_->underruns.load();
  stats.latency_us = state_->latency_us.load();
  return stats;
}

Result<void> AudioSystem::Start(rex::apu::IAudioDriver* device) {
  State& s = *state_;
  if (s.thread.joinable()) {
    return Err(ErrorCategory::kRuntime, "audio system already started");
  }
  s.driver = device;
  s.stop = false;
  s.device_open = false;
  s.reopen_wait = 0;
  s.reopen_failed = false;
  s.channels = 2;
  s.out_samples = 0;
  s.out_pos = 0;
  s.out_channels = 0;
  s.ring = {};
  s.refill = 0;
  s.reserve = {};
  s.bursts = {};
  if (settings_.max_queued_frames.Get() == 12) s.reserve.frames = 1024;
  s.start_clock = false;
  s.report = Clock::now();
  s.logged_period = 0;
  s.periods = s.silence = 0;

  s.mix_period = [this](u32 out_channels) {
    State& s = *state_;
    s.pad = false;
    std::array<bool, kMaxStreams> have{};
    std::array<QueuedFrame, kMaxStreams> taken;
    std::array<u32, kMaxStreams> generations{};
    {
      std::lock_guard lock(s.mutex);
      const auto now = Clock::now();
      for (u32 i = 0; i < kMaxStreams; ++i) {
        Slot& slot = s.slots[i];
        if (!slot.open) {
          continue;
        }
        generations[i] = slot.generation;
        if (slot.queue.empty()) {
          s.underruns.fetch_add(1);
          // Opening a stream can precede its first sound by several seconds.
          s.pad |= slot.received;
          continue;
        }
        taken[i] = slot.queue.front();
        slot.queue.pop_front();
        have[i] = true;
        s.latency_sum_us += static_cast<u64>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - taken[i].submitted)
                .count());
        ++s.latency_count;
        if (slot.on_frame_played) {
          slot.on_frame_played();
        }
      }
      if (now - s.latency_window >= std::chrono::seconds(1)) {
        s.latency_us = s.latency_count ? static_cast<u32>(s.latency_sum_us / s.latency_count) : 0;
        s.latency_sum_us = 0;
        s.latency_count = 0;
        s.latency_window = now;
      }
    }

    s.pad = s.pad && std::none_of(have.begin(), have.end(), [](bool h) { return h; });
    const f64 limit = settings_.peak_limit.Get();
    s.planar.fill(0.0f);
    for (u32 i = 0; i < kMaxStreams; ++i) {
      MixSlot& slot = s.mix_slots[i];
      if (generations[i] == 0) {
        slot = MixSlot{};
        continue;
      }
      if (slot.generation != generations[i]) {
        slot = MixSlot{};
        slot.generation = generations[i];
      }
      if (!have[i]) {
        continue;
      }
      slot.guard.Apply(taken[i].samples, limit);
      for (u32 k = 0; k < rex::apu::kAudioFrameSamples; ++k) {
        s.planar[k] += taken[i].samples[k];
      }
    }

    const bool muted =
        settings_.mute.Get() || (settings_.mute_unfocused.Get() && !s.focused.load());
    const f32 master_target = muted ? 0.0f : static_cast<f32>(settings_.gain.Get());
    f32 constant_gain = master_target;
    if (s.master_applied != master_target) {
      RampGain(s.planar.data(), rex::apu::kAudioChannelSamples, s.master_applied, master_target);
      constant_gain = 1.0f;
    }
    s.master_applied = master_target;

    if (out_channels == rex::apu::kAudioFrameChannels) {
      const SurroundWeights weights{static_cast<f32>(settings_.center.Get()),
                                    static_cast<f32>(settings_.surround.Get()),
                                    static_cast<f32>(settings_.lfe.Get())};
      MixSurround(s.out.data(), s.planar.data(), rex::apu::kAudioChannelSamples, weights,
                  constant_gain);
    } else {
      MixStereo(s.out.data(), s.planar.data(), rex::apu::kAudioChannelSamples, StereoWeights{},
                constant_gain);
    }
    s.limiter.Apply(s.out.data(), rex::apu::kAudioChannelSamples, out_channels);
    s.out_channels = out_channels;
    s.out_samples = out_channels * rex::apu::kAudioChannelSamples;
    s.out_pos = 0;
  };

  auto make_fill = [this] {
    return rex::apu::AudioFill([this](std::span<f32> samples, u32 channels) {
      State& s = *state_;
      std::lock_guard lock(s.mix_mutex);
      const auto now = Clock::now();
      const size_t period = samples.size() / channels;
      const size_t queue = settings_.max_queued_frames.Get() * kAudioChannelSamples;
      const bool running = s.ring.Buffered();
      const bool same_channels = s.ring.Channels() == channels;
      // SDL's rate conversion can alternate between adjacent frame counts.
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
      const size_t peak = s.bursts.Add(static_cast<uint64_t>(ms.count()), period);
      const size_t grouped = s.bursts.GroupReserve(queue);
      const size_t target = s.ring.ShortTarget(period, std::max(s.reserve.frames, grouped));
      size_t tail = 0;
      bool silence = false;
      if (running && same_channels && period <= queue && !target) {
        tail = s.ring.Size() * channels;
        silence = s.ring.Pull(samples.first(tail));
      }
      const bool changed = s.ring.Configure(period, channels, queue, target, peak);
      if (changed &&
          (!same_channels || running != s.ring.Buffered() ||
           period + 1 < s.logged_period || period > s.logged_period + 1)) {
        s.logged_period = period;
        REXAPU_INFO("audio output: period={} channels={} queue={} clocked={}",
                    period, channels, queue, s.ring.Buffered());
      }
      if (s.ring.Buffered()) {
        if (!running && s.out_channels == channels && s.out_pos < s.out_samples) {
          s.ring.Push({s.out.data() + s.out_pos, s.out_samples - s.out_pos}, s.pad);
        }
        s.out_pos = s.out_samples;
        // A new route can pull immediately, before the first timer tick.
        // Prime once and retain the old tail rather than play it, pad the
        // rest and start the next burst with no scheduling margin.
        if (changed && !running && period > queue && s.ring.Size() < period) {
          std::fill(samples.begin(), samples.end(), 0.f);
          silence = true;
        } else if (!running) {
          // Start the short-period cushion without muting a whole pull.
          while (s.ring.Size() < period) {
            s.mix_period(channels);
            s.ring.Push({s.out.data(), s.out_samples}, s.pad);
            s.out_pos = s.out_samples;
          }
          silence = s.ring.Pull(samples);
        } else {
          silence = s.ring.Pull(samples);
        }
        if (target == 1 && period <= queue && s.ring.Size() <= kAudioChannelSamples) {
          // Save the sub-block tail for the next direct callback. A device
          // aligned with the clock may never drain the last fraction itself.
          s.out_pos = 0;
          s.out_samples = static_cast<u32>(s.ring.Size() * channels);
          s.out_channels = channels;
          s.pad = s.ring.Pull({s.out.data(), s.out_samples});
          s.ring.Configure(period, channels, queue);
        }
        s.refill = s.ring.RefillBlocks();
        if (!running) {
          {
            std::lock_guard wake_lock(s.wake_mutex);
            s.start_clock = true;
          }
          s.wake.notify_one();
        }
      } else {
        size_t done = tail;
        while (done < samples.size()) {
          if (s.out_pos >= s.out_samples || s.out_channels != channels) {
            s.mix_period(channels);
          }
          silence |= s.pad;
          const size_t count = std::min<size_t>(samples.size() - done, s.out_samples - s.out_pos);
          std::copy_n(s.out.data() + s.out_pos, count, samples.data() + done);
          done += count;
          s.out_pos += static_cast<u32>(count);
        }
      }
      if (period <= queue &&
          s.reserve.Observe(period, settings_.interactive.load(std::memory_order_relaxed), silence)) {
        REXAPU_INFO("audio output: target reserve={} frames", s.reserve.frames);
      }
      ++s.periods;
      s.silence += silence;
      if (now - s.report >= std::chrono::minutes(1)) {
#ifdef __ANDROID__
        REXAPU_INFO("audio output: periods={} silence={} peak50={} cushion={} latency_ms={}",
                    s.periods, s.silence, s.bursts.maximum, s.ring.Reserve(),
                    Output().latency_ms.load());
#else
        REXAPU_INFO("audio output: periods={} silence={} peak50={} cushion={}", s.periods,
                    s.silence, s.bursts.maximum, s.ring.Reserve());
#endif
        s.bursts.maximum = 0;
        s.report = now;
        s.periods = s.silence = 0;
      }
    });
  };

  const u32 wanted_channels = settings_.force_stereo.Get() ? 2u : rex::apu::kAudioFrameChannels;
  if (s.driver) {
    if (auto opened = s.driver->OpenDevice(wanted_channels, make_fill())) {
      s.channels = *opened;
      s.device_open = true;
    } else {
      REXAPU_WARN("the audio device did not open, {}", opened.error().message);
      s.reopen_failed = true;
    }
  }
  s.thread = std::thread([this, make_fill, wanted_channels] {
    State& s = *state_;
    auto next = Clock::now() + kPeriod;
    auto watch = Clock::now() + kDeviceWatch;
    bool clocked = false;
    for (;;) {
      const bool pulled = s.driver && s.device_open;
      {
        std::unique_lock lock(s.wake_mutex);
        const auto deadline = !pulled ? next : clocked ? std::min(next, watch) : watch;
        s.wake.wait_until(lock, deadline, [&] { return s.stop || s.start_clock; });
        if (s.stop) {
          break;
        }
        if (s.start_clock) {
          s.start_clock = false;
          clocked = pulled;
          next = Clock::now();
        }
      }
      if (pulled) {
        if (clocked && Clock::now() >= next) {
          std::lock_guard lock(s.mix_mutex);
          clocked = s.ring.Buffered();
          // Return at most one extra credit per tick while rebuilding the
          // reserve. Never ask the guest for an entire burst in one go.
          for (int i = 0; i < 2 && s.ring.Fits(kAudioChannelSamples); ++i) {
            if (i) {
              if (!s.refill) break;
              std::lock_guard slots(s.mutex);
              if (std::any_of(s.slots.begin(), s.slots.end(), [](const Slot& slot) {
                    return slot.open && slot.queue.size() < 2;
                  })) break;
            }
            s.mix_period(static_cast<u32>(s.ring.Channels()));
            // A late guest can still meet the device deadline. Spend the
            // reserve first and only pad at the actual pull.
            if (!s.pad) {
              s.ring.Push({s.out.data(), s.out_samples}, false);
              if (i) {
                --s.refill;
              }
            }
            s.out_pos = s.out_samples;
          }
          next += kPeriod;
          if (next + kDeviceWatch < Clock::now()) {
            next = Clock::now() + kPeriod;
          }
        }
        if (Clock::now() < watch) {
          continue;
        }
        watch = Clock::now() + kDeviceWatch;
        if (s.driver->IsDeviceLost()) {
          REXAPU_WARN("the audio device was lost");
          s.driver->CloseDevice();
          s.device_open = false;
          clocked = false;
          s.ring = {};
#ifdef __ANDROID__
          s.bursts = {};
          s.reserve = {};
          s.logged_period = 0;
#endif
          s.channels = 2;
          s.reopen_wait = kReopenPeriods;
          next = Clock::now() + kPeriod;
        }
      } else {
        next += kPeriod;
        if (next < Clock::now()) {
          next = Clock::now() + kPeriod;
        }
        {
          std::lock_guard lock(s.mix_mutex);
          s.mix_period(s.channels.load());
          s.out_pos = s.out_samples;
        }
        if (s.driver) {
          if (s.reopen_wait > 0) {
            --s.reopen_wait;
          } else if (auto opened = s.driver->OpenDevice(wanted_channels, make_fill())) {
            s.channels = *opened;
            s.device_open = true;
            if (s.reopen_failed) {
              REXAPU_INFO("the audio device opened");
            }
            s.reopen_failed = false;
          } else {
            if (!s.reopen_failed) {
              REXAPU_WARN("the audio device did not reopen, {}", opened.error().message);
            } else {
              REXAPU_DEBUG("the audio device still did not reopen, {}", opened.error().message);
            }
            s.reopen_failed = true;
            s.reopen_wait = kReopenPeriods;
          }
        }
      }
    }
    if (s.driver && s.device_open) {
      s.driver->CloseDevice();
      s.device_open = false;
    }
  });
  return Ok();
}

void AudioSystem::Stop() {
  if (!state_->thread.joinable()) {
    return;
  }
  {
    std::lock_guard lock(state_->wake_mutex);
    state_->stop = true;
  }
  state_->wake.notify_all();
  state_->thread.join();
  state_->driver = nullptr;
  state_->channels = 2;
}

}  // namespace rex::apu
