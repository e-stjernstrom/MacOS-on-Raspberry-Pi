#pragma once
#include <cstdint>
#include <string>

// Non-Android Linux stub for iDroid/gpu/host/display_out.hpp.
// Without --display, gpu-host copies rendered Metal IOSurfaces back into shared
// IOSurface memory, which ikernel serves directly over --panel-port to
// mac-web-panel.py and hdmi-panel (no Android AHardwareBuffer/AImageReader needed).
class DisplayOut {
 public:
  void hide() {}  // no window of ours to hide
  explicit DisplayOut(void (*)(const char*, ...)) {}
  bool start(uint32_t, uint32_t, const std::string&) { return false; }
  void* window() const { return nullptr; }
  uint32_t width() const { return 0; }
  uint32_t height() const { return 0; }
  bool showing() { return false; }
  void note_presented() {}
};
