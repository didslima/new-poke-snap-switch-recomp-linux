// SPDX-License-Identifier: MIT
// A stand-in for generated/unimplemented.cpp that is part of the repository, for tests/platform/hle_core_linux_test.cpp only.
// The real file is derived from the imports of the user's own game binary and is not in the repository (CI has an empty placeholder), but the test checks how
// hle::bind_all() treats generated stubs: that there are many, that a symbol which also has an override is bound once, and that nothing is lost. A fixed table
// of nn:: symbols tests exactly that on every machine. It is not linked into the game or into any other test.
#include <array>
#include <cstddef>
#include <utility>

#include "../../runtime/hle/hle.h"

namespace {

// Symbols that have no override in the HLE tables (the real file lists them the same way). The first is implemented by the OS layer (runtime/os/os_thread.cpp),
// not by an hle override, which is why the real table carries a stub for it.
constexpr const char *kNames[] = {
    "_ZN2nn2os20GetCurrentCoreNumberEv",
    "_ZN2nn2os32SetMemoryAllocatorForThreadLocalEPFPvmmEPFvS1_mE",
    "_ZN2nn2os11GetHostArgcEv",
    "_ZN2nn2os11GetHostArgvEv",
    "_ZN2nn2os16GetCurrentThreadEv",
    "_ZN2nn2os24GetThreadCurrentPriorityEPKNS0_10ThreadTypeE",
    "_ZN2nn2os20ChangeThreadPriorityEPNS0_10ThreadTypeEi",
    "_ZN2nn2os20TimedWaitSystemEventEPNS0_15SystemEventTypeENS_8TimeSpanE",
    "_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE",
    "_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE",
    "_ZN2nn5test01ProbeA0Ev", "_ZN2nn5test01ProbeA1Ev", "_ZN2nn5test01ProbeA2Ev", "_ZN2nn5test01ProbeA3Ev", "_ZN2nn5test01ProbeA4Ev",
    "_ZN2nn5test01ProbeA5Ev", "_ZN2nn5test01ProbeA6Ev", "_ZN2nn5test01ProbeA7Ev", "_ZN2nn5test01ProbeA8Ev", "_ZN2nn5test01ProbeA9Ev",
    "_ZN2nn5test01ProbeB0Ev", "_ZN2nn5test01ProbeB1Ev", "_ZN2nn5test01ProbeB2Ev", "_ZN2nn5test01ProbeB3Ev", "_ZN2nn5test01ProbeB4Ev",
    "_ZN2nn5test01ProbeB5Ev", "_ZN2nn5test01ProbeB6Ev", "_ZN2nn5test01ProbeB7Ev", "_ZN2nn5test01ProbeB8Ev", "_ZN2nn5test01ProbeB9Ev",
    "_ZN2nn5test01ProbeC0Ev", "_ZN2nn5test01ProbeC1Ev", "_ZN2nn5test01ProbeC2Ev", "_ZN2nn5test01ProbeC3Ev", "_ZN2nn5test01ProbeC4Ev",
    "_ZN2nn5test01ProbeC5Ev", "_ZN2nn5test01ProbeC6Ev", "_ZN2nn5test01ProbeC7Ev", "_ZN2nn5test01ProbeC8Ev", "_ZN2nn5test01ProbeC9Ev",
    "_ZN2nn5test01ProbeD0Ev", "_ZN2nn5test01ProbeD1Ev", "_ZN2nn5test01ProbeD2Ev", "_ZN2nn5test01ProbeD3Ev", "_ZN2nn5test01ProbeD4Ev",
    "_ZN2nn5test01ProbeD5Ev", "_ZN2nn5test01ProbeD6Ev", "_ZN2nn5test01ProbeD7Ev", "_ZN2nn5test01ProbeD8Ev", "_ZN2nn5test01ProbeD9Ev",
    "_ZN2nn5test01ProbeE0Ev", "_ZN2nn5test01ProbeE1Ev", "_ZN2nn5test01ProbeE2Ev", "_ZN2nn5test01ProbeE3Ev", "_ZN2nn5test01ProbeE4Ev",
    "_ZN2nn5test01ProbeE5Ev", "_ZN2nn5test01ProbeE6Ev", "_ZN2nn5test01ProbeE7Ev", "_ZN2nn5test01ProbeE8Ev", "_ZN2nn5test01ProbeE9Ev",
};
constexpr size_t kCount = sizeof kNames / sizeof kNames[0];
static_assert(kCount > 50, "hle_core_linux_test expects more than 50 generated stubs");

template <size_t I>
void stub(Cpu *c) { hle::unimplemented(c, kNames[I]); }

template <size_t... I>
constexpr auto make_table(std::index_sequence<I...>) { return std::array<hle::StubEntry, sizeof...(I) + 1>{{{kNames[I], &stub<I>}..., {nullptr, nullptr}}}; }

const auto kStubs = make_table(std::make_index_sequence<kCount>{});
struct Install { Install() { hle::set_generated_stubs(kStubs.data(), kCount); } } g_install;

}  // namespace
