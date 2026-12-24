#pragma once
#include <chrono>
#include <cstdint>
#include <string>

// Stand-in for iDroid's gpu/host/display_out.hpp where there is no Android app to show pictures.
// On the Pi, gpu-host is started without --display: it copies each drawn IOSurface back into shared
// memory, and ikernel hands that to hdmi-panel and mac-web-panel.py. So no method here is ever
// reached at run time. They only have the shapes gpu-host.cpp is compiled against.
class DisplayOut {
 public:
  struct Shown { uint32_t swap; uint64_t glass_ns; int64_t lead_ns; uint32_t budget; uint64_t delivery; };
  using ReleaseFn = void (*)(void*, uint64_t, uint64_t);
  using AdmitFn = bool (*)(void*, uint64_t);
  explicit DisplayOut(void (*)(const char*, ...)) {}
  bool start(uint32_t, uint32_t, const std::string&) { return false; }
  void hide() {}
  void* window() const { return nullptr; }
  uint32_t width() const { return 0; }
  uint32_t height() const { return 0; }
  int64_t display_period_ns() const { return 0; }
  bool showing() { return false; }
  bool wait_until_showing(std::chrono::milliseconds) { return false; }
  template <class F, class A> void set_release_callback(F, void*, A) {}
  bool defer_release(uint64_t, uint64_t, uint64_t) { return false; }
  void begin_unname(uint64_t) {}
  void end_unname(uint64_t) {}
  void note_presented(uint32_t = 0, uint64_t = 0) {}
  void forget_presented(uint32_t) {}
  void note_drawn(uint32_t) {}
  int take_shown(Shown*, int, uint64_t, unsigned) { return 0; }
};
// The slower of the guest's frame time and the display's (0: the display's is not known).
inline int64_t display_clamp_period_ns(int64_t guest, int64_t display) { return display > guest ? display : guest; }
