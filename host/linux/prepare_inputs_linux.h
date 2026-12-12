// SPDX-License-Identifier: MIT
// `snap_boot_linux prepare-inputs`: the setup step RecompLauncher runs (recomplauncher.json "prepare"). It checks the five prebuilt inputs the Linux
// port needs and stages them in one folder, so the game starts from there whatever happens to the picked files. It never builds anything: the
// Windows game-generation pipeline (builder/) is not part of the Linux port, so the ELFs and AOT libraries come from the user. See docs/recomplauncher.md.
#pragma once

#include <cstdio>
#include <string>

namespace snap_linux {

struct PrepareInputs {
    std::string main_elf, sdk_elf, main_lib, sdk_lib;   // --main, --sdk, --main-lib, --sdk-lib
    std::string romfs;                                  // --romfs: the extracted RomFS folder (linked, never copied: it is several GB)
    std::string stage_dir;                              // --stage-dir: where the staged copy goes ({data}/game-inputs)
};

// 0 staged; 2 an input is missing or fails the preflight (nothing is written); 3 staging failed (the previous stage, if any, is kept).
// Writes `progress <0..1> <text>` lines to `out` (RecompLauncher shows them) and the reasons to `err`.
// The staged folder holds main.elf, sdk.elf, libsnap_main.a, libsnap_sdk.a (copies, SHA-256 checked), a `romfs` symlink to the real folder, and
// stage.json (written last: its presence means the stage is complete). The folder is replaced as a whole by rename, never edited in place.
int run_prepare_inputs(const PrepareInputs &in, std::FILE *out, std::FILE *err);

// Staged file names, shared with recomplauncher.json and the tests.
inline constexpr const char *kStageMainElf = "main.elf";
inline constexpr const char *kStageSdkElf = "sdk.elf";
inline constexpr const char *kStageMainLib = "libsnap_main.a";
inline constexpr const char *kStageSdkLib = "libsnap_sdk.a";
inline constexpr const char *kStageRomfs = "romfs";
inline constexpr const char *kStageManifest = "stage.json";

}  // namespace snap_linux
