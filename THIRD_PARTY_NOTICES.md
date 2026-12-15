# Third-party notices

This project adapts and vendors permissively licensed third-party source code (primarily MIT, along with BSD-2-Clause / CC0-1.0
components) and bundles third-party binaries in Linux release AppImages — notably `usr/bin/nstool` (MIT, BSD-2-Clause, and
Apache-2.0 selected from Mbed TLS's dual `Apache-2.0 OR GPL-2.0-or-later` license), `usr/lib/libSDL3.so.0` (zlib License), and
the self-contained `usr/bin/shader_harness/` runtime (.NET / Ryujinx shader translator, MIT). Each adapted source file keeps a
header naming its source and copyright holder, and release AppImages bundle this notice file together with full license texts
under `usr/share/doc/snap-recomp/`. No GPL-only or AGPL code is copied or distributed in release AppImages (`libmbedtls` is
explicitly selected and redistributed under Apache-2.0; Unicorn 2.1.4 GPL-2.0 is a test-only reference tool never linked or
shipped). Generated game C and build outputs stay under `generated/` and `build/` (both git-ignored); no copyrighted game
assets or decryption keys are ever included or distributed.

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

## Bundled Linux AppImage helper: nstool v1.9.2

Linux release AppImages bundle a pinned x86_64 build of `nstool` (`usr/bin/nstool`), compiled from source by
`scripts/build-nstool.sh`, to decrypt and extract user-supplied Nintendo Switch NSP/XCI/NCA containers locally using the user's
own `prod.keys`. `nstool` statically links its five pinned submodules below. Release AppImages also bundle this notice file at
`usr/share/doc/snap-recomp/THIRD_PARTY_NOTICES.md` and the complete Apache-2.0 license text at
`usr/share/doc/snap-recomp/licenses/Apache-2.0.txt`.

| Component | Repository and pinned commit | License | Copyright |
|---|---|---|---|
| `nstool` v1.9.2 | https://github.com/jakcron/nstool @ `e89ea84bd70c11b67ebec9153fb4a446f18a9d3d` | MIT | Copyright (c) 2019 Jack |
| `libfmt` (submodule `deps/libfmt`) | https://github.com/jakcron/libfmt @ `b03b081e026ceb1226b45de926babe629d6c0688` | MIT (with optional binary-redistribution exception) | Copyright (c) 2012 - present, Victor Zverovich |
| `liblz4` (submodule `deps/liblz4`) | https://github.com/jakcron/liblz4 @ `561775a11e00cbd21a45031c64068cb5e1242608` | BSD-2-Clause | Copyright (c) 2011-2016, Yann Collet |
| `libmbedtls` (submodule `deps/libmbedtls`, clone of Mbed TLS 2.16.5) | https://github.com/jakcron/libmbedtls @ `74346376dd035e9fbc161cdb80afc646b72fde86` | Apache-2.0 (selected from dual `Apache-2.0 OR GPL-2.0-or-later`; `LICENSE` specifies `apache-2.0.txt`, no `NOTICE` file present) | Copyright The Mbed TLS Contributors |
| `libpietendo` (submodule `deps/libpietendo`) | https://github.com/jakcron/libpietendo @ `5d50d02f8f3b8918bdfbbb599b8c4c1628660d89` | MIT | Copyright (c) 2022 Jack |
| `libtoolchain` (submodule `deps/libtoolchain`) | https://github.com/jakcron/libtoolchain @ `578d170f5b294e4a9feb3cc2d504896e846f204e` | MIT | Copyright (c) 2019-2022 Jack (jakcron) |

Other third-party runtime binaries bundled in Linux release AppImages:
- `usr/lib/libSDL3.so.0` — Simple DirectMedia Layer 3 (zlib License, Copyright (C) 1997-2026 Sam Lantinga).
- `usr/bin/shader_harness/` — self-contained Linux x86_64 .NET runtime (MIT, Copyright (c) .NET Foundation and Contributors) and Ryujinx / Ryubing `Ryujinx.Graphics.Shader` (MIT, Copyright (c) Ryujinx Team and Contributors).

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

### nstool v1.9.2 (MIT)

Source: https://github.com/jakcron/nstool @ `e89ea84bd70c11b67ebec9153fb4a446f18a9d3d` (`LICENSE`)

```text
MIT License

Copyright (c) 2019 Jack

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

### libfmt (MIT with optional exception)

Source: https://github.com/jakcron/libfmt @ `b03b081e026ceb1226b45de926babe629d6c0688` (`LICENSE.rst`)

```text
Copyright (c) 2012 - present, Victor Zverovich

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

--- Optional exception to the license ---

As an exception, if, as a result of your compiling your source code, portions
of this Software are embedded into a machine-executable object form of such
source code, you may redistribute such embedded portions in such object form
without including the above copyright and permission notices.
```

### liblz4 (BSD-2-Clause)

Source: https://github.com/jakcron/liblz4 @ `561775a11e00cbd21a45031c64068cb5e1242608` (`LICENSE`)

```text
LZ4 Library
Copyright (c) 2011-2016, Yann Collet
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:

* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.

* Redistributions in binary form must reproduce the above copyright notice, this
  list of conditions and the following disclaimer in the documentation and/or
  other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```

### libpietendo (MIT)

Source: https://github.com/jakcron/libpietendo @ `5d50d02f8f3b8918bdfbbb599b8c4c1628660d89` (`LICENSE`)

```text
MIT License

Copyright (c) 2022 Jack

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

### libtoolchain (MIT)

Source: https://github.com/jakcron/libtoolchain @ `578d170f5b294e4a9feb3cc2d504896e846f204e` (`LICENSE`)

```text
libtoolchain
Copyright (c) 2019-2022 Jack (jakcron)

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

### libmbedtls / Mbed TLS 2.16.5 (Apache-2.0 selected from Apache-2.0 OR GPL-2.0-or-later)

Source: https://github.com/jakcron/libmbedtls @ `74346376dd035e9fbc161cdb80afc646b72fde86` (`LICENSE`, `apache-2.0.txt`)
Copyright: `Copyright The Mbed TLS Contributors`
Selected license: Apache License, Version 2.0 (complete text also stored in `licenses/Apache-2.0.txt` and bundled in release
AppImages at `usr/share/doc/snap-recomp/licenses/Apache-2.0.txt`).

```text
                                 Apache License
                           Version 2.0, January 2004
                        http://www.apache.org/licenses/

   TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION

   1. Definitions.

      "License" shall mean the terms and conditions for use, reproduction,
      and distribution as defined by Sections 1 through 9 of this document.

      "Licensor" shall mean the copyright owner or entity authorized by
      the copyright owner that is granting the License.

      "Legal Entity" shall mean the union of the acting entity and all
      other entities that control, are controlled by, or are under common
      control with that entity. For the purposes of this definition,
      "control" means (i) the power, direct or indirect, to cause the
      direction or management of such entity, whether by contract or
      otherwise, or (ii) ownership of fifty percent (50%) or more of the
      outstanding shares, or (iii) beneficial ownership of such entity.

      "You" (or "Your") shall mean an individual or Legal Entity
      exercising permissions granted by this License.

      "Source" form shall mean the preferred form for making modifications,
      including but not limited to software source code, documentation
      source, and configuration files.

      "Object" form shall mean any form resulting from mechanical
      transformation or translation of a Source form, including but
      not limited to compiled object code, generated documentation,
      and conversions to other media types.

      "Work" shall mean the work of authorship, whether in Source or
      Object form, made available under the License, as indicated by a
      copyright notice that is included in or attached to the work
      (an example is provided in the Appendix below).

      "Derivative Works" shall mean any work, whether in Source or Object
      form, that is based on (or derived from) the Work and for which the
      editorial revisions, annotations, elaborations, or other modifications
      represent, as a whole, an original work of authorship. For the purposes
      of this License, Derivative Works shall not include works that remain
      separable from, or merely link (or bind by name) to the interfaces of,
      the Work and Derivative Works thereof.

      "Contribution" shall mean any work of authorship, including
      the original version of the Work and any modifications or additions
      to that Work or Derivative Works thereof, that is intentionally
      submitted to Licensor for inclusion in the Work by the copyright owner
      or by an individual or Legal Entity authorized to submit on behalf of
      the copyright owner. For the purposes of this definition, "submitted"
      means any form of electronic, verbal, or written communication sent
      to the Licensor or its representatives, including but not limited to
      communication on electronic mailing lists, source code control systems,
      and issue tracking systems that are managed by, or on behalf of, the
      Licensor for the purpose of discussing and improving the Work, but
      excluding communication that is conspicuously marked or otherwise
      designated in writing by the copyright owner as "Not a Contribution."

      "Contributor" shall mean Licensor and any individual or Legal Entity
      on behalf of whom a Contribution has been received by Licensor and
      subsequently incorporated within the Work.

   2. Grant of Copyright License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      copyright license to reproduce, prepare Derivative Works of,
      publicly display, publicly perform, sublicense, and distribute the
      Work and such Derivative Works in Source or Object form.

   3. Grant of Patent License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      (except as stated in this section) patent license to make, have made,
      use, offer to sell, sell, import, and otherwise transfer the Work,
      where such license applies only to those patent claims licensable
      by such Contributor that are necessarily infringed by their
      Contribution(s) alone or by combination of their Contribution(s)
      with the Work to which such Contribution(s) was submitted. If You
      institute patent litigation against any entity (including a
      cross-claim or counterclaim in a lawsuit) alleging that the Work
      or a Contribution incorporated within the Work constitutes direct
      or contributory patent infringement, then any patent licenses
      granted to You under this License for that Work shall terminate
      as of the date such litigation is filed.

   4. Redistribution. You may reproduce and distribute copies of the
      Work or Derivative Works thereof in any medium, with or without
      modifications, and in Source or Object form, provided that You
      meet the following conditions:

      (a) You must give any other recipients of the Work or
          Derivative Works a copy of this License; and

      (b) You must cause any modified files to carry prominent notices
          stating that You changed the files; and

      (c) You must retain, in the Source form of any Derivative Works
          that You distribute, all copyright, patent, trademark, and
          attribution notices from the Source form of the Work,
          excluding those notices that do not pertain to any part of
          the Derivative Works; and

      (d) If the Work includes a "NOTICE" text file as part of its
          distribution, then any Derivative Works that You distribute must
          include a readable copy of the attribution notices contained
          within such NOTICE file, excluding those notices that do not
          pertain to any part of the Derivative Works, in at least one
          of the following places: within a NOTICE text file distributed
          as part of the Derivative Works; within the Source form or
          documentation, if provided along with the Derivative Works; or,
          within a display generated by the Derivative Works, if and
          wherever such third-party notices normally appear. The contents
          of the NOTICE file are for informational purposes only and
          do not modify the License. You may add Your own attribution
          notices within Derivative Works that You distribute, alongside
          or as an addendum to the NOTICE text from the Work, provided
          that such additional attribution notices cannot be construed
          as modifying the License.

      You may add Your own copyright statement to Your modifications and
      may provide additional or different license terms and conditions
      for use, reproduction, or distribution of Your modifications, or
      for any such Derivative Works as a whole, provided Your use,
      reproduction, and distribution of the Work otherwise complies with
      the conditions stated in this License.

   5. Submission of Contributions. Unless You explicitly state otherwise,
      any Contribution intentionally submitted for inclusion in the Work
      by You to the Licensor shall be under the terms and conditions of
      this License, without any additional terms or conditions.
      Notwithstanding the above, nothing herein shall supersede or modify
      the terms of any separate license agreement you may have executed
      with Licensor regarding such Contributions.

   6. Trademarks. This License does not grant permission to use the trade
      names, trademarks, service marks, or product names of the Licensor,
      except as required for reasonable and customary use in describing the
      origin of the Work and reproducing the content of the NOTICE file.

   7. Disclaimer of Warranty. Unless required by applicable law or
      agreed to in writing, Licensor provides the Work (and each
      Contributor provides its Contributions) on an "AS IS" BASIS,
      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
      implied, including, without limitation, any warranties or conditions
      of TITLE, NON-INFRINGEMENT, MERCHANTABILITY, or FITNESS FOR A
      PARTICULAR PURPOSE. You are solely responsible for determining the
      appropriateness of using or redistributing the Work and assume any
      risks associated with Your exercise of permissions under this License.

   8. Limitation of Liability. In no event and under no legal theory,
      whether in tort (including negligence), contract, or otherwise,
      unless required by applicable law (such as deliberate and grossly
      negligent acts) or agreed to in writing, shall any Contributor be
      liable to You for damages, including any direct, indirect, special,
      incidental, or consequential damages of any character arising as a
      result of this License or out of the use or inability to use the
      Work (including but not limited to damages for loss of goodwill,
      work stoppage, computer failure or malfunction, or any and all
      other commercial damages or losses), even if such Contributor
      has been advised of the possibility of such damages.

   9. Accepting Warranty or Additional Liability. While redistributing
      the Work or Derivative Works thereof, You may choose to offer,
      and charge a fee for, acceptance of support, warranty, indemnity,
      or other liability obligations and/or rights consistent with this
      License. However, in accepting such obligations, You may act only
      on Your own behalf and on Your sole responsibility, not on behalf
      of any other Contributor, and only if You agree to indemnify,
      defend, and hold each Contributor harmless for any liability
      incurred by, or claims asserted against, such Contributor by reason
      of your accepting any such warranty or additional liability.

   END OF TERMS AND CONDITIONS

   APPENDIX: How to apply the Apache License to your work.

      To apply the Apache License to your work, attach the following
      boilerplate notice, with the fields enclosed by brackets "[]"
      replaced with your own identifying information. (Don't include
      the brackets!)  The text should be enclosed in the appropriate
      comment syntax for the file format. We also recommend that a
      file or class name and description of purpose be included on the
      same "printed page" as the copyright notice for easier
      identification within third-party archives.

   Copyright [yyyy] [name of copyright owner]

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
```
