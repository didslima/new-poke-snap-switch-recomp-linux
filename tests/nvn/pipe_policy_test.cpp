// SPDX-License-Identifier: MIT
// nvn_pipe_policy.h: which draws may skip while a pipeline compiles, and when a frame is held (last good frame).
#include <cstdio>

#include "nvn_pipe_policy.h"

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("CHECK FAILED line %d: %s\n", __LINE__, #c); g_fail++; } } while (0)

int main() {
  using namespace nvn;
  // DS_DW is the depth-write bit of the packed depth/stencil state.
  const uint64_t dw0 = 0, dw1 = 1ull << DS_DW;
  CHECK(PipelineSkipSafeFor(1, dw0, false));       // blended, no depth write: may skip
  CHECK(!PipelineSkipSafeFor(1, dw1, false));      // blended but writes depth: must be built
  CHECK(!PipelineSkipSafeFor(0, dw0, false));      // opaque: must be built
  CHECK(!PipelineSkipSafeFor(0, dw1, false));      // opaque depth writer: must be built
  CHECK(PipelineSkipSafeFor(0, dw1, true));        // SNAP_PIPELINE_SKIP_ALL=1 restores skip-anything

  PipelineHold h;
  CHECK(!h.Decide(5, false, false));               // nothing shown yet: the first frame always goes out
  for (int i = 1; i <= PipelineHold::kMaxHolds; i++) CHECK(h.Decide(3, false, false));   // 12 holds in a row
  CHECK(!h.Decide(3, false, false));               // the 13th frame is presented as it is, so a stuck compile cannot freeze the picture
  CHECK(h.Decide(3, false, false));                // and the count starts over
  CHECK(!h.Decide(0, false, false));               // a frame with no skipped draws is presented and ends the run
  CHECK(h.run == 0);

  PipelineHold g; g.shownOnce = true;
  CHECK(!g.Decide(2, true, false));                // swapchain recreation: never hold
  CHECK(!g.Decide(2, false, true));                // photo shutter window: never hold
  CHECK(g.Decide(2, false, false));

  PipelineHold off; off.shownOnce = true; off.enabled = false;
  CHECK(!off.Decide(9, false, false));             // SNAP_PIPELINE_HOLD=0

  std::printf("pipe_policy_test: %s\n", g_fail ? "FAILED" : "ok");
  return g_fail ? 1 : 0;
}
