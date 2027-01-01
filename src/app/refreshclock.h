// Game frames due per pass of a loop that waits for the display (Android,
// Linux). The passes' spacing alone doesn't tell the refresh rate: a device
// that misses some refreshes (a 120 Hz handheld managing 60-70 pictures a
// second, a slow phone) mixes passes of one and two, and a rate taken from the
// middle one, each pass counted as at least one refresh, ran the game up to a
// fifth too fast and unevenly. Here the time gone by is counted in refreshes,
// what's left over carried on, so the game keeps its speed whatever the passes
// do; the rate is the display's own unless the passes are steady.
#pragma once
#include <algorithm>
#include <cmath>

class RefreshClock {
public:
  explicit RefreshClock(double frameRate) : rate_(frameRate) {}

  // A pass, `dt` seconds after the last; `reported`: the display's refresh
  // rate as the system gives it (0: unknown). Returns the game frames due.
  int pass(double dt, double reported) {
    seen_[n_++ % kLook] = (float)dt;
    hz_ = rateNow(reported);
    perFrame_ = locked(hz_);
    if (dt > 0.1) {  // stalled (a dialog, the app in the background): resumed, not caught up
      carry_ = owed_ = 0;
      return 1;
    }
    carry_ += dt;
    const int refreshes = std::max(0, (int)std::lround(carry_ * hz_));
    carry_ -= refreshes / hz_;
    // (the rest eased towards nothing, so a rate a hair off never leaves it at
    // half a refresh, where the passes' small jitter would count 0, 2, 0, 2)
    carry_ *= 0.95;
    // (on a whole multiple of the game's rate each frame gets the same number
    // of refreshes, else the game time owed decides)
    owed_ += perFrame_ ? (double)refreshes / perFrame_ : refreshes / hz_ * rate_;
    // (three at most a pass; what a long pass leaves over follows in the next
    // ones, up to three more, so hitches don't slow the game down)
    const int frames = std::min((int)(owed_ + 1e-6), 3);
    owed_ = std::clamp(owed_ - frames, 0.0, 3.0);
    return frames;
  }

  // After a pause: the spacing seen before it is forgotten.
  void restart() {
    n_ = 0;
    carry_ = owed_ = 0;
  }

  double hz() const { return hz_; }
  int perFrame() const { return perFrame_; }  // refreshes per game frame, 0 = not a whole number

private:
  static constexpr int kLook = 48;

  // Refreshes per game frame when the rate is a whole multiple of the game's
  // 60.1 fps (within 2.5%: a 60 or 120 Hz display is a little under), else 0.
  int locked(double hz) const {
    const int k = (int)std::lround(hz / rate_);
    return k >= 1 && std::fabs(hz / k - rate_) / rate_ < 0.025 ? k : 0;
  }

  // Steady passes (three in four alike): theirs, exact. Else the display's
  // own, as last measured if that agrees with it (some systems round it).
  double rateNow(double reported) {
    if (n_ >= kLook) {
      float d[kLook];
      std::copy(seen_, seen_ + kLook, d);
      std::nth_element(d, d + kLook / 2, d + kLook);
      const float mid = d[kLook / 2];
      const int alike = (int)std::count_if(d, d + kLook, [mid](float x) { return std::fabs(x - mid) <= 0.1f * mid; });
      if (mid > 0.002f && alike >= kLook * 3 / 4) return measured_ = 1.0 / mid;
    }
    if (reported < 20) return measured_ > 0 ? measured_ : 60.0;
    return measured_ > 0 && std::fabs(measured_ / reported - 1) < 0.02 ? measured_ : reported;
  }

  double rate_;
  float seen_[kLook] = {};
  int n_ = 0;
  double hz_ = 60, measured_ = 0;
  int perFrame_ = 1;
  double carry_ = 0;  // seconds not counted as refreshes yet
  double owed_ = 0;   // game frames
};
