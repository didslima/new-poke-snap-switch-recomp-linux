// SPDX-License-Identifier: MIT
// Two small decisions about draws whose pipeline is still compiling, kept free of Vulkan and the game so tests/nvn/pipe_policy_test.cpp can exercise them
// (the callers are GetPipeline in nvn_draw.cpp and PresentWindowOnce in nvn_vk.cpp).
#pragma once
#include <cstdint>

#include "nvn_state.h"

namespace nvn {

// May a draw be dropped for a frame while its pipeline compiles? Only a blended draw that writes no depth (particles, glows, water overlays): opaque
// draws and depth writers are scene geometry and depth pre-passes, and dropping them leaves a black scene with the transparents on top.
// skipAll (SNAP_PIPELINE_SKIP_ALL=1) restores the old skip-anything behaviour.
inline bool PipelineSkipSafeFor(uint32_t blendEn, uint64_t dsBits, bool skipAll) {
  if (skipAll) return true;
  DsSt dsv; dsv.bits = dsBits;
  return blendEn != 0 && DsGet(dsv, DS_DW, 1) == 0;
}

// Last-good-frame retention. A frame with draws skipped for a pending pipeline is not presented (the display keeps the previous image), at most
// kMaxHolds in a row so a stuck compile can never freeze the picture; never before the first shown frame, while the swapchain is being recreated
// or during the photo shutter window (nothing is skipped there).
struct PipelineHold {
  static constexpr int kMaxHolds = 12;
  bool enabled = true;      // SNAP_PIPELINE_HOLD=0 turns it off
  int run = 0;              // holds in a row
  bool shownOnce = false;   // a real frame has been presented
  // skippedDraws: draws skipped since the last present. Returns true to hold this frame (do not acquire/blit/present).
  bool Decide(uint32_t skippedDraws, bool needRecreate, bool shutterWindow) {
    if (enabled && skippedDraws && shownOnce && run < kMaxHolds && !needRecreate && !shutterWindow) { run++; return true; }
    run = 0;
    shownOnce = true;
    return false;
  }
};

}  // namespace nvn
