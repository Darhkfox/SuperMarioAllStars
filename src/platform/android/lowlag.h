// Input lag on Android: how long a button takes to reach the screen, and
// keeping it short.
//
// Left to itself the loop runs ahead of the display: a buffer comes free, the
// next picture is drawn at once and joins the one or two already waiting, so it
// (and the buttons read for it) is seen a few refreshes later, 17 ms each on a
// 60 Hz screen. wait(), called before the buttons are read, holds the pass
// until the display has taken the last picture, so none queue up, and then for
// as long as this device can spare: the buttons are read, the frame is run and
// drawn, and the next refresh takes it.
//
// The display takes a picture at the same moment of each refresh. Android 8+
// tells when it took one (EGL_ANDROID_get_frame_timestamps), but some
// milliseconds afterwards, so the moments to come are worked out from the last
// ones (tickAfter) and the answers only keep that right and show pictures that
// came too late. Those first widen the time kept in hand; a device with none to
// spare is left its queue (it's what lets it work ahead), for 10 s at first,
// longer each time. Without the extension nothing is waited for.
#pragma once
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <time.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

class LowLag {
public:
  // Before the buttons are read. `hz`: the display's refresh rate; `busy`: a
  // level is loading (late pictures say nothing about the device then);
  // `scene`: the launcher or a game (what one had time for says nothing about
  // the other).
  void wait(bool on, double hz, bool busy, int scene) {
    if (hz > 20) refresh_ = (int64_t)(1e9 / hz);
    if (on != on_ || scene != scene_) {
      on_ = on;
      scene_ = scene;
      offUntil_ = 0;
      rest_ = kRest;
      spare_ = kSpare;
      newStart();
    }
    collect();
    const int64_t t0 = now();
    const bool was = waiting_;
    waiting_ = ok_ && on && last().id && tick_ && t0 >= offUntil_;
    if (waiting_) {
      if (!was || queued_ >= 3) drain();
      // (what's left of the refresh after the work and the time in hand)
      const int64_t start = tickAfter(last().swapped) + room();
      if (start > t0 && start < t0 + 2 * refresh_) sleepUntil(start);
    }
    busy_ = busy;
    read_ = now();
  }

  void beforeSwap() {
    const EGLSurface s = eglGetCurrentSurface(EGL_DRAW);
    if (s != surface_) attach(s);  // (a new one after a pause)
    id_ = 0;
    if (ok_ && !nextId_(display_, surface_, &id_)) id_ = 0;
    drawn_ = now();
  }

  void afterSwap() {
    Pic& p = ring_[++at_ % kRing];
    p = Pic();
    p.id = id_;
    p.read = read_;
    p.drawn = drawn_;
    p.swapped = now();
    p.judged = waiting_ && !busy_;
  }

  // From reading the buttons to their picture on the screen, ms (a running average; 0: not told).
  double lagMs() const { return ok_ && known_ ? lag_ : 0; }
  bool waiting() const { return waiting_; }
  bool resting() const { return on_ && now() < offUntil_; }
  double workMs() const { return work_ / 1e6; }
  double roomMs() const { return waiting_ ? room() / 1e6 : 0; }

private:
  struct Pic {
    EGLuint64KHR id = 0;
    int64_t read = 0, drawn = 0, swapped = 0;
    bool judged = false, taken = false, shown = false;
  };
  static constexpr int kRing = 7;  // (the system remembers eight)
  static constexpr int64_t kPending = -2, kReady = 500000, kSpare = 5000000;
  static constexpr double kRest = 10;

  static int64_t now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
  }
  static void sleepUntil(int64_t at) {
    const timespec t = {(time_t)(at / 1000000000), (long)(at % 1000000000)};
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr);
  }

  Pic& last() { return ring_[at_ % kRing]; }
  int64_t room() const { return std::clamp<int64_t>(refresh_ - work_ - spare_, 0, refresh_ * 2 / 3); }

  // The first moment the display can take a picture handed over at `t`.
  int64_t tickAfter(int64_t t) const {
    const int64_t d = t + kReady - tick_;
    return tick_ + (d <= 0 ? -(-d / refresh_) : (d + refresh_ - 1) / refresh_) * refresh_;
  }

  void newStart() {
    count_ = lates_ = over_ = good_ = queued_ = 0;
    known_ = false;
  }

  void attach(EGLSurface s) {
    surface_ = s;
    display_ = eglGetCurrentDisplay();
    ok_ = false;
    for (Pic& p : ring_) p = Pic();
    tick_ = 0;
    newStart();
    if (s == EGL_NO_SURFACE) return;
    const char* ext = eglQueryString(display_, EGL_EXTENSIONS);
    if (!ext || !strstr(ext, "EGL_ANDROID_get_frame_timestamps")) return;
    nextId_ = (PFNEGLGETNEXTFRAMEIDANDROIDPROC)eglGetProcAddress("eglGetNextFrameIdANDROID");
    times_ = (PFNEGLGETFRAMETIMESTAMPSANDROIDPROC)eglGetProcAddress("eglGetFrameTimestampsANDROID");
    const auto has = (PFNEGLGETFRAMETIMESTAMPSUPPORTEDANDROIDPROC)eglGetProcAddress("eglGetFrameTimestampSupportedANDROID");
    shown_ = has && has(display_, s, EGL_DISPLAY_PRESENT_TIME_ANDROID);
    ok_ = nextId_ && times_ && eglSurfaceAttrib(display_, s, EGL_TIMESTAMPS_ANDROID, EGL_TRUE);
  }

  // A picture's moment, ns; kPending if it's yet to come, another negative or 0 if it isn't told.
  int64_t when(EGLuint64KHR id, EGLint what) {
    EGLnsecsANDROID v = -1;
    return times_(display_, surface_, id, 1, &what, &v) ? (int64_t)v : 0;
  }

  // The answers there are by now, oldest picture first.
  void collect() {
    if (!ok_) return;
    for (int i = 1; i <= kRing; i++) {
      Pic& p = ring_[(at_ + i) % kRing];
      if (!p.id || p.taken) continue;
      const int64_t v = when(p.id, EGL_COMPOSITION_LATCH_TIME_ANDROID);
      if (v == kPending) break;
      p.taken = true;
      if (v > 0) took(p, v);
    }
    // (when it was shown is known a few refreshes later; not every device
    // tells: then it's put a refresh after it was taken)
    Pic& p = ring_[(at_ + 2) % kRing];
    if (shown_ && p.id && p.taken && !p.shown) {
      p.shown = true;
      const int64_t v = when(p.id, EGL_DISPLAY_PRESENT_TIME_ANDROID);
      if (v > 0) lagOf(v - p.read);
    }
  }

  void lagOf(int64_t ns) {
    const double ms = ns / 1e6;
    if (ms <= 0 || ms > 300) return;
    lag_ = known_ ? lag_ + (ms - lag_) * 0.05 : ms;
    known_ = true;
  }

  void took(const Pic& p, int64_t v) {
    // The display's rhythm, eased towards each answer (they wobble a little)
    if (!tick_) tick_ = v;
    const int64_t d = v - tick_;
    const int64_t near = tick_ + (int64_t)std::llround((double)d / refresh_) * refresh_, off = v - near;
    if (std::llabs(off) < refresh_ / 5) {
      tick_ = near + off / 8;
      strays_ = 0;
    } else if (++strays_ >= 4) {
      tick_ = v;  // (it changed)
      strays_ = 0;
    }
    if (!shown_) lagOf(v + refresh_ - p.read);
    if (!p.judged) {
      queued_ = 0;
      return;
    }
    // The work: from the buttons to the picture finished, on the high side (not
    // counted behind a late one: drawing then waits for a buffer)
    const int64_t work = std::max(p.drawn, when(p.id, EGL_RENDERING_COMPLETE_TIME_ANDROID)) - p.read;
    if (!queued_) work_ += (std::min(work, refresh_ * 2) - work_) / (work > work_ ? 8 : 128);
    // (buttons read right at a refresh are for the next one)
    judge(v - tickAfter(p.read + 1000000) > refresh_ / 2, work > refresh_);
  }

  // Was it late, taken a refresh or more after it could have been? Late ones in
  // a row count once: the first makes the next ones queue behind it.
  void judge(bool late, bool over) {
    if (late) {
      if (++queued_ == 1) {
        // (a second one within half a minute: more time in hand, if there is any)
        const int64_t t = now();
        if (room() <= 0) lates_++;
        else if (t - lateAt_ < 30000000000ll) spare_ = std::min(spare_ + 2000000, refresh_);
        lateAt_ = t;
      }
    } else {
      queued_ = 0;
    }
    over_ = over ? over_ + 1 : 0;
    // (a missed refresh shows less the shorter it is: 3 at 60 Hz, 6 at 120)
    if (lates_ >= std::max<int64_t>(3, 50000000 / refresh_) || over_ >= 40) {
      offUntil_ = now() + (int64_t)(rest_ * 1e9);
      rest_ = std::min(rest_ * 2, 300.0);
      count_ = lates_ = over_ = good_ = queued_ = 0;
    } else if (++count_ >= 1200) {
      good_ = lates_ ? 0 : good_ + 1;
      count_ = lates_ = 0;
      if (good_ >= 3) {  // (3600 pictures without)
        good_ = 0;
        rest_ = std::max(rest_ / 2, kRest);
        spare_ = std::max(spare_ - 1000000, kSpare);
      }
    }
  }

  // Pictures wait in line since one was late: this pass waits for the last of them.
  void drain() {
    const int64_t give = now() + 3 * refresh_;
    while (when(last().id, EGL_COMPOSITION_LATCH_TIME_ANDROID) == kPending && now() < give) sleepUntil(now() + 500000);
    queued_ = 0;
  }

  PFNEGLGETNEXTFRAMEIDANDROIDPROC nextId_ = nullptr;
  PFNEGLGETFRAMETIMESTAMPSANDROIDPROC times_ = nullptr;
  EGLDisplay display_ = EGL_NO_DISPLAY;
  EGLSurface surface_ = EGL_NO_SURFACE;
  bool ok_ = false, shown_ = false, on_ = true, busy_ = false, waiting_ = false, known_ = false;
  EGLuint64KHR id_ = 0;
  Pic ring_[kRing];
  unsigned at_ = 0;
  int64_t refresh_ = 16666667, tick_ = 0, read_ = 0, drawn_ = 0, offUntil_ = 0, lateAt_ = 0;
  int64_t work_ = 8000000, spare_ = kSpare;
  int scene_ = -1, count_ = 0, lates_ = 0, over_ = 0, good_ = 0, queued_ = 0, strays_ = 0;
  double rest_ = kRest, lag_ = 0;
};
