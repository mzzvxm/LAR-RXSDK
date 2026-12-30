#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include <span>
#include <vector>

namespace rex::apu {

// Count rendered frames so suspended devices and loading screens do not
// consume the five minutes of clean playback needed to remove one step.
class AudioReserve {
 public:
  size_t frames = 0;

  bool Observe(size_t period, bool interactive, bool padded) {
    if (!interactive) return false;
    cooldown_ -= std::min(cooldown_, period);
    if (padded) {
      clean_ = 0;
      if (cooldown_ || frames >= 4800) return false;
      cooldown_ = 2 * 48000;
      frames = std::min<size_t>(4800, frames + 1024);
      return true;
    }
    if (frames && (clean_ += period) >= 300 * 48000) {
      clean_ = 0;
      frames = ((frames - 1) / 1024) * 1024;
      return true;
    }
    return false;
  }

 private:
  size_t clean_ = 0, cooldown_ = 0;
};

// Measure callback groups without allocating in the driver. Keep the peak
// for ten seconds after its last occurrence, across minute reports.
class BurstWindow {
 public:
  size_t Add(uint64_t ms, size_t frames) {
    if (previous_ && (frames > previous_ * 2 || previous_ > frames * 2)) {
      // A route change must not give a speaker the old headset's reserve.
      count_ = sum_ = peak_ = immediate_ = 0;
    }
    previous_ = frames;
    while (count_ && ms - recent_[head_].ms >= 50) Pop();
    if (count_ == recent_.size()) Pop();
    recent_[(head_ + count_++) % recent_.size()] = {ms, frames};
    sum_ += frames;
    maximum = std::max(maximum, sum_);
    // Only count requests closer together than one guest credit. A late
    // callback can make an ordinary 50 ms window look like a large drain.
    size_t group = 0;
    for (size_t i = count_; i; --i) {
      const auto& request = recent_[(head_ + i - 1) % recent_.size()];
      if (ms - request.ms >= 5) break;
      group += request.frames;
    }
    if (ms >= immediate_expiry_ || group >= immediate_) {
      immediate_ = group;
      immediate_expiry_ = ms + 10000;
    }
    if (ms >= expiry_ || sum_ >= peak_) {
      peak_ = sum_;
      expiry_ = ms + 10000;
    }
    return peak_;
  }

  size_t GroupReserve(size_t queue) const {
    return immediate_ > queue ? immediate_ - queue + 512 : 0;
  }

  size_t maximum = 0;

 private:
  struct Request { uint64_t ms; size_t frames; };
  std::array<Request, 128> recent_{};
  size_t previous_ = 0;
  size_t head_ = 0, count_ = 0, sum_ = 0, peak_ = 0;
  size_t immediate_ = 0;
  uint64_t expiry_ = 0, immediate_expiry_ = 0;
  void Pop() {
    sum_ -= recent_[head_].frames;
    head_ = (head_ + 1) % recent_.size();
    --count_;
  }
};

// The mixer writes one guest block per tick. Only the device side follows
// the hardware clock. All counts below are frames, not interleaved samples.
class PeriodBuffer {
 public:
  size_t Reserve() const { return reserve_; }

  bool Configure(size_t period, size_t channels, size_t queue, size_t cushion = 0,
                 size_t burst = 0) {
    // A drain can straddle two callbacks even when most pulls arrive alone.
    // Keep the second callback ready before the first pair is observed.
    const size_t target = period > queue ? std::max(period, burst > period ? burst - period : 0) + 1024
                                        : cushion;
    if (period == period_ && channels == channels_ && queue == queue_ && target == reserve_) {
      return false;
    }
    const bool keep = Buffered() && target != 0 && channels == channels_;
    reserve_ = target;
    period_ = period;
    channels_ = channels;
    queue_ = queue;
    if (!keep) {
      head_ = size_ = 0;
      phase_ = 0;
    }
    if (Buffered() && Capacity() > pad_.size()) {
      // Keep unread audio in order across a change of device period.
      std::vector<float> data(Capacity() * channels);
      std::vector<unsigned char> pad(Capacity());
      for (size_t i = 0; i < size_; ++i) {
        const size_t j = (head_ + i) % pad_.size();
        std::copy_n(&data_[j * channels], channels, &data[i * channels]);
        pad[i] = pad_[j];
      }
      data_.swap(data);
      pad_.swap(pad);
      head_ = 0;
    } else if (Buffered()) {
      data_.resize(pad_.size() * channels);
    }
    return true;
  }

  // Slew toward a nearly empty ring before handing its last samples
  // back to the direct callback. Never discard a tail on the last step.
  size_t ShortTarget(size_t period, size_t requested) const {
    return !requested && Buffered() && size_ > period ? 1 : requested;
  }

  bool Buffered() const { return reserve_ != 0; }
  size_t RefillBlocks() const {
    // Ignore the ordinary variation between two adjacent timer ticks.
    return size_ + 512 < reserve_ ? (reserve_ - size_) / 256 : 0;
  }
  size_t Channels() const { return channels_; }
  size_t Size() const { return size_; }
  bool Fits(size_t frames) const {
    // Reuse all allocated space while the old route's tail plays out.
    // Shrinking the limit immediately can stop credits for a whole burst.
    return Buffered() && size_ + frames <= pad_.size();
  }

  void Push(std::span<const float> samples, bool silence) {
    const size_t frames = samples.size() / channels_;
    size_t pos = (head_ + size_) % pad_.size();
    const size_t first = std::min(frames, pad_.size() - pos);
    std::copy_n(samples.data(), first * channels_, &data_[pos * channels_]);
    std::copy_n(samples.data() + first * channels_, (frames - first) * channels_, data_.data());
    std::fill_n(&pad_[pos], first, silence);
    std::fill_n(pad_.data(), frames - first, silence);
    size_ += frames;
  }

  // A slow device leaves more in reserve. Slew the read position by a
  // fraction of a sample instead of skipping or repeating whole blocks.
  bool Pull(std::span<float> output) {
    const size_t frames = output.size() / channels_;
    const double error = double(size_) - double(frames + reserve_);
    const double rate = 1 + std::clamp((error - std::clamp(error, -128., 128.)) /
                                          256000., -0.002, 0.002);
    bool silence = false;
    for (size_t i = 0; i < frames; ++i) {
      if (!size_) {
        std::fill(output.begin() + i * channels_, output.end(), 0.f);
        phase_ = 0;
        return true;
      }
      size_t next = size_ > 1 ? (head_ + 1) % pad_.size() : head_;
      silence |= pad_[head_] != 0;
      for (size_t c = 0; c < channels_; ++c) {
        float a = data_[head_ * channels_ + c];
        float b = data_[next * channels_ + c];
        output[i * channels_ + c] = a + (b - a) * static_cast<float>(phase_);
      }
      phase_ += rate;
      const size_t advance = std::min(size_, static_cast<size_t>(phase_));
      phase_ -= advance;
      head_ = (head_ + advance) % pad_.size();
      size_ -= advance;
    }
    return silence;
  }

 private:
  // A skipped callback must not stop the clock and withhold guest credits.
  // This is space for a late drain, not an additional refill target.
  size_t Capacity() const {
    const size_t slack = period_ > queue_ ? 2 * period_ : std::max<size_t>(2048, reserve_);
    return period_ + reserve_ + slack;
  }
  size_t reserve_ = 0;
  size_t period_ = 0, channels_ = 0, queue_ = 0;
  size_t head_ = 0, size_ = 0;
  double phase_ = 0;
  std::vector<float> data_;
  std::vector<unsigned char> pad_;
};

}  // namespace rex::apu
