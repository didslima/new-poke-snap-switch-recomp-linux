// SPDX-License-Identifier: MIT
// Linux HDR display-peak query: reads the atomic peak cached on the SDL3 main/event thread
// (zero SDL calls or SDL_Window* dereferences from the NVN present thread).
#include "../nvn_hdr.h"

namespace snap_hdr {

float QueryDisplayPeak(void* /*nativeWindow*/) {
  return CachedDisplayPeak();
}

}  // namespace snap_hdr

// The state HDR photo copies (host/linux/photoexport_posix.cpp, weak default there: "no HDR") are made with. Returns 1 while an HDR swapchain is active.
extern "C" int snap_hdr_photo_state(float* paper, float* peak, float* expand) {
  if (!snap_hdr::Active()) return 0;
  if (paper) *paper = snap_hdr::Paper();
  if (peak) *peak = snap_hdr::Peak();
  if (expand) *expand = snap_hdr::ExpandAmount();
  return 1;
}
