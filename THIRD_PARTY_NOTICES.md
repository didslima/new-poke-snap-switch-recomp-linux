# Third-party notices

This project adapts MIT-licensed code. Each adapted file keeps a header naming its source and copyright holder; this file
lists them with the exact commits and the license texts. No GPL or AGPL code is copied. Nothing here is distributed;
generated game C and build outputs stay under `generated/` and `build/` (both git-ignored).

## Adapted code

| Component | Source and commit | License | Files |
|---|---|---|---|
| AArch64-to-C lifter, FP/SIMD lowering, jump-table resolver, function discovery and C emitter, register/flag planning | TotK Recomp (https://github.com/valentderah/totk-pc-recomp) @ `7a37fc3c346cd6f2b3c80637effb27b880ce817b`, Copyright (c) 2026 Valiantsin Dzerakh; itself adapted from LAS Recomp (https://github.com/peiikai/LASRecomp) @ `da35b83a9611d046a9a681aae668d7085954d37f`, Copyright (c) 2026 Peiikai | MIT (both) | `recomp/lifter.py`, `recomp/simd_c.py`, `recomp/jumptables.py`, `recomp/flags.py`, `recomp/regs.py`, `recomp/module.py`, `recomp/patches.py`, `recomp/gen.py` (trimmed to discovery, Emitter, chunk_text), `recomp/elfimg.py` (rewrite of `nso.py` for ELF input) |
| Guest CPU header, SIMD/FP helpers, software fma | same as above (`runtime/cpu.h`, `simd.h`, `simd_fp.h`, `fma.c`) | MIT | `runtime/cpu.h`, `runtime/simd.h`, `runtime/simd_fp.h`, `runtime/fma.c` |
| Differential test harness and operand generators | same as above (`tests/diff/common.py`, `tests/diff/harness.c`, `tests/diff/func.py`) | MIT | `tests/diff_common.py`, `tests/snap_harness.c`, `tests/snap_func.py` |
| Software fma and AES S-box constants | musl libc `src/math/fma.c`, `fmaf.c`, Copyright (c) 2005-2020 Rich Felker and contributors; the AES S-box in `runtime/simd.h` is the public FIPS-197 table | MIT / public | `runtime/fma.c`, `runtime/simd.h` |
| ASTC LDR decoder | LAS Recomp `runtime/nvn/astc.c` (see above), written from the Khronos Data Format spec | MIT | `runtime/nvn/nvn_astc.cpp` |
| NVN ABI values (cross-checked only) | TotK Recomp `runtime/nvn.h` and LAS Recomp `runtime/nvn/formats.c`; values are compared against, no header is vendored | MIT | `runtime/nvn/nvn_types.h` |
| Offline Maxwell-to-SPIR-V harness | Ryujinx / Ryubing shader translator `Ryujinx.Graphics.Shader` and `Ryujinx.ShaderTools`, Copyright (c) Ryujinx Team and Contributors; `Directory.Packages.props` is a copy of the Ryujinx central package file. The translator is referenced from a local checkout under `tools/ref/`, not vendored | MIT | `scripts/shader_harness/` |
| SSBH SHDR container layout | ssbh_lib, Copyright (c) 2020 Smash Ultimate Research Group; format facts only, no code copied | MIT | `scripts/nushdb_parse.py` |
| Translator patches 0005 (storage image write capability), 0006 (initialise unlinked vertex outputs), 0007 (position always invariant) in `scripts/xlate_patches/`; Maxwell-vs-Vulkan checklist behind the provoking-vertex, 32-lane subgroup pin and custom border color code in `runtime/nvn/` | Astral Chain PC Recomp (`tools/xlate/patches/`, `docs/maxwell.md`), commit e858fc6795df278a63850d4c8f44a3a85e1481e5, Copyright (c) 2026 Valiantsin Dzerakh; the patches carry earlier MacNativeGames and TotK Recomp work | MIT | Patches adapted to the Ryubing tree and applied to a build-time copy; the Vulkan code is written for this project from the checklist |
| Temporal upscaler stack: front end (scene jitter through viewports, Halton phase count, camera-cut resets), camera motion-vector compute shader, NGX driver-core route for DLSS/DLAA (hand-declared NGX ABI, no NVIDIA library linked) and the XeSS loader (hand-declared XeSS ABI) | Astral Chain PC Recomp (`runtime/vk_dlaa.c`, `vk_xess.c`, `vk_fsr3.c`, `runtime/shaders/dlaa_mv.comp`), commit e858fc6795df278a63850d4c8f44a3a85e1481e5, Copyright (c) 2026 Valiantsin Dzerakh | MIT | `runtime/nvn/upscale/upscale.cpp`, `upscale_dlss.cpp`, `upscale_xess.cpp`, `shaders/upscale_mv.comp` (scene detection is Snap's own: pass-graph targets and the Evaluation tag) |
| FidelityFX API headers (build-time include only, from the local SDK copy, not vendored) | AMD FidelityFX SDK v1.1.4 (FSR 3.1.4), `ffx-api/include/ffx_api/` | MIT | used by `runtime/nvn/upscale/upscale_fsr.cpp`; `amd_fidelityfx_vk.dll`, `nvngx_dlss.dll` and `libxess.dll` are loaded at run time from local copies (`tools/{amd,nvidia,intel}/SOURCES.md`) and never committed. The builder release zip carries none of them: the builder and the launcher download them from the vendor after the user accepts the vendor license (AMD FidelityFX SDK 2.4.0 signed DLL, NVIDIA RTX SDKs license for `nvngx_dlss.dll`, Intel Simplified Software License for `libxess.dll`); the license texts are saved next to the files under `licenses/upscalers/`. See `analysis/release/builder-plan.md`, "Upscalers are fetched, not shipped" |
| FidelityFX SDK v1.1.4 (minimal MIT FSR 3.1.4 Vulkan subset) | Advanced Micro Devices, Inc., FidelityFX SDK v1.1.4 (`third_party/FidelityFX/LICENSE.txt`) | MIT | vendored MIT subset in `third_party/FidelityFX/` (`ffx_fsr3upscaler`, Vulkan backend `ffx_vk`, and precompiled SPIR-V permutations including Lanczos LUT) used by the native Linux FSR 3.1 Super Resolution backend (`runtime/nvn/linux/upscale_fsr_linux.cpp`, CMake target `snap_ffx_fsr3_linux`) |
| Ed25519 signature verification for the Linux updater (vendored unmodified, no primitive written here) | Monocypher 4.0.2, Loup Vaillant, commit `0d85f98c9d9b0227e42cf795cb527dff372b40a4`; `src/monocypher.{c,h}` and `src/optional/monocypher-ed25519.{c,h}` | BSD-2-Clause or CC0-1.0 | `third_party/monocypher/` (pins and hashes in its README.md) |

Files written for this project (no third-party code): `recomp/snap_common.py`, `recomp/snap_diff.py`,
`recomp/snap_coverage.py`, `runtime/snap_rt_abort.c`.

Reference only, not copied: Kirikae (https://github.com/Cor3Duo/kirikae) @ `304a1093114f9ddbe268897e2ddb5576676d9b11`
(MIT/Apache-2.0), kept in `tools/ref/kirikae` for the bake-off.

## Tools used (not redistributed)

- LLVM/clang/lld 23.1.5, official Windows release, Apache-2.0 with LLVM exceptions.
- Unicorn 2.1.4 (GPL-2.0), test-only reference emulator in a private venv; never linked into or shipped with the generator or runtime.
- Capstone (BSD-3-Clause), pyelftools (public domain), NumPy (BSD-3-Clause).

## Project logo

`docs/logo/snap-recomp-logo.svg` is original artwork made for this project. Its lettering is outlines drawn from the Rubik Bold typeface,
Copyright (c) 2015 by Hubert & Fischer, licensed under the SIL Open Font License, Version 1.1 (https://openfontlicense.org). The font
software itself is not included.

## Button icon art

The Xbox and PlayStation button pictures of the "Button icons" setting come from Kenney's Input Prompts pack, version 1.5A
(creation date 11-07-2026), https://kenney.nl/assets/input-prompts, by Kenney (www.kenney.nl). License: Creative Commons CC0 1.0
Universal (public domain dedication, https://creativecommons.org/publicdomain/zero/1.0/); attribution is not required, and is given
here anyway. Used: the colored face buttons, shoulder and trigger buttons, menu and view buttons, D-pads and sticks from the "Xbox
Series" and "PlayStation Series" sets (Default style, 64x64 PNG). `scripts/mods/make_button_icons.py` packs 52 of those PNGs into one
atlas, embedded as `runtime/nvn/nvn_btnicon_atlas.h`. The pack itself is not in the repository. The game's own button textures are
never copied: the renderer reads them from the user's copy while it runs (`analysis/mods/button_icons.md`).

## License texts

### TotK Recomp (MIT)

MIT License

Copyright (c) 2026 Valiantsin Dzerakh

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

### LAS Recomp (MIT)

MIT License

Copyright (c) 2026 Peiikai

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

This license covers LAS Recomp's own code. It does not cover The Legend of Zelda: Link's Awakening or any other
Nintendo property, nor the third-party components in third_party/, which keep their own licenses.

### Ryujinx / Ryubing (MIT)

MIT License

Copyright (c) Ryujinx Team and Contributors

### ssbh_lib (MIT)

MIT License

Copyright (c) 2020 Smash Ultimate Research Group

### musl libc (MIT)

Copyright (c) 2005-2020 Rich Felker, et al.

The full MIT permission and warranty text, as reproduced above for TotK Recomp, applies to the three entries in this
section.

## Dear ImGui (in-game controls overlay)

Dear ImGui v1.93.0 (https://github.com/ocornut/imgui), Copyright (c) 2014-2026 Omar Cornut, MIT. Vendored without changes except `imconfig.h`
(gamepad polling of the Win32 backend and the demo/debug windows are disabled; `imgui_demo.cpp` is not included) in
`runtime/ui/third_party/imgui/` (core, `imgui_impl_vulkan`, `imgui_impl_win32`, and `imgui_impl_dx11`, which the launcher window uses together
with the Win32 backend; same MIT entry). The license text is `runtime/ui/third_party/imgui/LICENSE.txt`:

```
The MIT License (MIT)

Copyright (c) 2014-2026 Omar Cornut

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### SMAA (MIT) and FidelityFX CAS (MIT)

Used by `runtime/nvn/nvn_aa.cpp` (`SNAP_AA=smaa`, `SNAP_SHARPEN`). `host/mods/shaders/smaa_aa.hlsl` wraps the reference `SMAA.hlsl` of
https://github.com/iryoku/smaa (fetched into `build/smaa_ref` by `host/mods/shaders/build_aa_shaders.ps1`, not stored here); the SPIR-V in
`runtime/nvn/nvn_aa_spv.h` is compiled from it, and the area and search lookup textures in that header are generated by the reference
`Scripts/AreaTex.py` and `Scripts/SearchTex.py`. `host/mods/shaders/cas.hlsl` implements the published AMD FidelityFX Contrast Adaptive
Sharpening algorithm.

SMAA license (reference `LICENSE.txt`):

Copyright (C) 2013 Jorge Jimenez (jorge@iryoku.com)
Copyright (C) 2013 Jose I. Echevarria (joseignacioechevarria@gmail.com)
Copyright (C) 2013 Belen Masia (bmasia@unizar.es)
Copyright (C) 2013 Fernando Navarro (fernandn@microsoft.com)
Copyright (C) 2013 Diego Gutierrez (diegog@unizar.es)

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the
following conditions: The above copyright notice and this permission notice shall be included in all copies or substantial portions of the
Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

FidelityFX CAS: Copyright (c) 2019 Advanced Micro Devices, Inc. All rights reserved. MIT License: permission is granted, free of charge, to
use, copy, modify, merge, publish, distribute, sublicense and sell copies of the software, subject to the above copyright notice and this
permission notice being included in all copies or substantial portions; the software is provided "AS IS" without warranty of any kind.

### Astral Chain PC Recomp (MIT)

MIT License

Copyright (c) 2026 Valiantsin Dzerakh

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the
following conditions: the above copyright notice and this permission notice shall be included in all copies or substantial portions of the
Software. The Software is provided "AS IS", without warranty of any kind.

### NewSnapRecomp (MIT)

Used in `host/mods/uipace.cpp`, `host/mods/uipace_core.h` and the hook table in `recomp/snap_gen.py` (interface pacing above 60 fps): the
method and the guest addresses and object layouts for the interface handler pacing, the pad sampling and the pause pointer are adapted from
its `docs/HIGH_FPS.md`, `newsnap/overlays/snap_ui_pace.c` and `patches/snap-2.0.1-ui-pace.txt`. The pause pointer time (`rt_gm_ui_pointer`: the frame time at `main+0x643ccc`, a 16-frame average, a hitch counted at its
own length, a 1 ms floor) follows its `snap_ui_pace_pointer`, and its FPS-02 list of the 1/60 sites was used to cross-check our own scan.

MIT License

Copyright (c) 2026 MatyMeatBoy and NewSnapRecomp contributors

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the
following conditions: the above copyright notice and this permission notice shall be included in all copies or substantial portions of the
Software. The Software is provided "AS IS", without warranty of any kind.
