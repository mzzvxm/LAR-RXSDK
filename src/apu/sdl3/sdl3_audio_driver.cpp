#include "apu/sdl3/sdl3_audio_driver.h"

#include <algorithm>
#include <array>
#include <format>

#include <SDL3/SDL.h>

#include <rex/apu/audio_driver.h>
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>
#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>

#ifdef __ANDROID__
#include <chrono>
#endif

namespace rex::apu::sdl3 {

namespace {

std::unique_ptr<IDriver> CreateDriver() {
  return std::make_unique<SDL3AudioDriver>();
}

void SDLCALL OnPull(void* userdata, SDL_AudioStream* stream, int additional_amount, int) {
  static_cast<SDL3AudioDriver*>(userdata)->Pull(stream, additional_amount);
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kAudio, "sdl3", {}, &CreateDriver}};

}  // namespace

std::string_view SDL3AudioDriver::GetName() const {
  return "sdl3";
}

Result<void> SDL3AudioDriver::Initialize(IDriverContext& context) {
  context_ = &context;
  Result<void> result = Ok();
  const Result<void> ran = context.RunOnUIThread([&result] {
#ifdef __ANDROID__
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "Game");
#endif
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
      result = Err(ErrorCategory::kPlatform,
                   std::format("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError()));
    }
  });
  if (!ran) {
    return ran;
  }
  return result;
}

void SDL3AudioDriver::Shutdown() {
  CloseDevice();
  if (context_) {
    if (const auto quit = context_->RunOnUIThread([] { SDL_QuitSubSystem(SDL_INIT_AUDIO); });
        !quit) {
      REXAPU_WARN("SDL audio was not stopped, {}", quit.error().message);
    }
    context_ = nullptr;
  }
}

Result<u32> SDL3AudioDriver::OpenDevice(u32 channels, AudioFill fill) {
  CloseDevice();
  fill_ = std::move(fill);
#ifdef __ANDROID__
  if (OpenAndroid()) return channels_;
  REXAPU_WARN("AAudio unavailable, using SDL playback");
#endif
  SDL_AudioSpec spec = {};
  spec.freq = static_cast<int>(kAudioSampleRate);
  spec.format = SDL_AUDIO_F32;
  spec.channels = static_cast<int>(channels);
  channels_ = channels;
  stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &OnPull, this);
  if (!stream_) {
    channels_ = 0;
    return Err<u32>(ErrorCategory::kPlatform,
                    std::format("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError()));
  }
  SDL_AudioSpec device = {};
  if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &device, nullptr) &&
      device.channels <= 2 && channels > 2) {
    SDL_DestroyAudioStream(stream_);
    spec.channels = 2;
    channels_ = 2;
    stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &OnPull, this);
    if (!stream_) {
      channels_ = 0;
      return Err<u32>(ErrorCategory::kPlatform,
                      std::format("SDL_OpenAudioDeviceStream() stereo failed: {}", SDL_GetError()));
    }
  }
  if (!SDL_ResumeAudioStreamDevice(stream_)) {
    const std::string why = SDL_GetError();
    CloseDevice();
    return Err<u32>(ErrorCategory::kPlatform,
                    std::format("SDL_ResumeAudioStreamDevice() failed: {}", why));
  }
  return channels_;
}

#ifdef __ANDROID__
// Use bounded writes on a dedicated thread. The mixer may take a lock and
// cannot run on an AAudio realtime callback. Avoid queuing two additional
// Bluetooth bursts in SDL before the track itself.
bool SDL3AudioDriver::OpenAndroid() {
  const unsigned route = Output().route.load();
  AAudioStreamBuilder* builder = nullptr;
  if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK) return false;
  AAudioStreamBuilder_setChannelCount(builder, 2);
  AAudioStreamBuilder_setSampleRate(builder, 48000);
  AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
  AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_GAME);
  AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStream* stream = nullptr;
  const auto result = AAudioStreamBuilder_openStream(builder, &stream);
  AAudioStreamBuilder_delete(builder);
  if (result != AAUDIO_OK) return false;

  const int burst = AAudioStream_getFramesPerBurst(stream);
  const int step = OutputTuning(burst).step;
  AAudioStream_setBufferSizeInFrames(stream, 2 * step);
  const int size = AAudioStream_getBufferSizeInFrames(stream);
  if (AAudioStream_getSampleRate(stream) != 48000 || AAudioStream_getChannelCount(stream) != 2 ||
      AAudioStream_getFormat(stream) != AAUDIO_FORMAT_PCM_FLOAT ||
      AAudioStream_requestStart(stream) != AAUDIO_OK) {
    AAudioStream_close(stream);
    return false;
  }
  channels_ = 2;
  output_ = stream;
  lost_ = false;
  writer_ = std::thread(&SDL3AudioDriver::WriteAndroid, this, burst, size, route);
  return true;
}

void SDL3AudioDriver::WriteAndroid(int burst, int size, unsigned route) {
  OutputTuning tuning(burst);
  const int step = tuning.step;
  const int capacity = AAudioStream_getBufferCapacityInFrames(output_);
  tuning.device = AAudioStream_getDeviceId(output_);
  tuning.route = route;
  bool logged = false;
  int offset = step;
  int probes = 0;
  int idle = 0;
  int until_probe = 0;
  scratch_.resize(step * channels_);
  while (!lost_ && route == Output().route.load()) {
    // SDL normally pauses its device when the activity leaves the screen.
    if (!Output().active.load()) {
      if (AAudioStream_requestPause(output_) != AAUDIO_OK) break;
      while (!lost_ && !Output().active.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
      }
      if (lost_ || route != Output().route.load() ||
          AAudioStream_requestStart(output_) != AAUDIO_OK) break;
    }
    if (offset == step) {
      fill_(std::span<f32>(scratch_), channels_);
      gain_.Apply(scratch_, channels_, Output().level.load());
      offset = 0;
    }
    const int written = AAudioStream_write(output_, scratch_.data() + offset * channels_,
                                           step - offset, 50000000);
    if (written < 0 || AAudioStream_getState(output_) == AAUDIO_STREAM_STATE_DISCONNECTED) break;
    if (!written) {
      if (++idle >= 12) break;
      continue;
    }
    idle = 0;
    offset += written;
    until_probe -= written;
    if (until_probe > 0) continue;
    until_probe = 12000;
    const int id = AAudioStream_getDeviceId(output_);
    if (tuning.RouteChanged(AAudioStream_getFramesPerBurst(output_), id, Output().route.load())) break;
    if (id) tuning.device = id;
    const int xruns = AAudioStream_getXRunCount(output_);
    const int target = tuning.NextSize(size, capacity, xruns);
    if (target > size) {
      const int actual = AAudioStream_setBufferSizeInFrames(output_, target);
      if (actual > 0) size = actual;
    }
    int64_t frame, stamp;
    int latency = -1;
    if (AAudioStream_getTimestamp(output_, CLOCK_MONOTONIC, &frame, &stamp) == AAUDIO_OK) {
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      latency = OutputTuning::LatencyMs(AAudioStream_getFramesWritten(output_), frame, stamp,
                                      ts.tv_sec * 1000000000LL + ts.tv_nsec);
    }
    Output().latency_ms = latency;
    if (!logged && (latency >= 0 || ++probes >= 5)) {
      REXAPU_INFO("audio output: AAudio write={} callback_requested=0 callback_given={} "
                  "burst={} buffer={} capacity={} perf={} usage={} latency_ms={}",
                  step, AAudioStream_getFramesPerDataCallback(output_), burst, size, capacity,
                  AAudioStream_getPerformanceMode(output_), AAudioStream_getUsage(output_), latency);
      logged = true;
    }
  }
  lost_ = true;
}
#endif

void SDL3AudioDriver::CloseDevice() {
#ifdef __ANDROID__
  if (output_) {
    lost_ = true;
    writer_.join();
    AAudioStream_requestStop(output_);
    AAudioStream_close(output_);
    output_ = nullptr;
    Output().latency_ms = -1;
  }
#endif
  if (stream_) {
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
  }
  channels_ = 0;
  fill_ = nullptr;
}

bool SDL3AudioDriver::IsDeviceLost() const {
#ifdef __ANDROID__
  if (output_) return lost_.load();
#endif
  return stream_ && SDL_GetAudioStreamDevice(stream_) == 0;
}

void SDL3AudioDriver::Pull(SDL_AudioStream* stream, int additional_amount) {
  const u32 samples = static_cast<u32>(std::max(additional_amount, 0)) / sizeof(f32);
  const u32 count = samples - samples % channels_;
  if (count == 0 || !fill_) {
    return;
  }
  scratch_.resize(count);
  fill_(std::span<f32>(scratch_.data(), count), channels_);
#ifdef __ANDROID__
  gain_.Apply(scratch_, channels_, Output().level.load());
#endif
  SDL_PutAudioStreamData(stream, scratch_.data(), static_cast<int>(count * sizeof(f32)));
}

Result<void> SDL3AudioProvider::Connect(IInterfaceFactory&) {
  rex::memory::SetTagName(rex::apu::kAPU, "APU");
  for (const char* name : {"audio_frame_latency_us", "buffer_queue_depth"}) {
    if (auto counter = rex::platform::RegisterCounter(name); !counter) {
      REXAPU_WARN("{}", counter.error().message);
    }
  }
  return Ok();
}

std::span<const DriverRegistration> SDL3AudioProvider::GetDrivers() const {
  return kDrivers;
}

}  // namespace rex::apu::sdl3

REX_DECLARE_MODULE(rex::apu::sdl3::SDL3AudioProvider)
