# HDR photo copies (Linux)

Ported from upstream v1.5.0 (`2e9e01e`, `docs/hdr-photos.md`). Off by default. With HDR output on, each photo that the photo export saves as `photo_<date>_<time>_<n>.png` is also written as `photo_<date>_<time>_<n>.hdr.png` next to it.

**This reconstructs highlights. It does not capture the scene's real light.** The game tone maps its scene to 8-bit sRGB before any photo is made, and the exported photo reads that 8-bit picture. The HDR file is made from it with the same inverse tone map and roll-off the HDR display path uses (`runtime/nvn/shaders/hdr.frag`): the bright end above 75% of white is lifted by `SNAP_HDR_EXPAND` and rolled off toward the display peak. A highlight the game had already clipped stays a flat bright patch; it only gets brighter.

## Turn it on

| How | Setting |
| --- | --- |
| F1 > Photos > "HDR photo copies" (restart) | settings key `hdr_photos` |
| Environment | `SNAP_HDR_PHOTOS=1` |

It needs both **"Save a PNG of every photo"** (`photo_export`) and **HDR output** (`SNAP_HDR=hdr10` or `scrgb`, settings key `gfx_hdr`) with a compositor and display that give an HDR swapchain (Wayland with HDR enabled, for example; X11 reports no HDR). If HDR output is off or fell back to SDR the log says `[hdrphoto] HDR photo copies are on but HDR output is off ... nothing is written` and no file is made. The normal PNG is written either way.

## Differences from upstream (on purpose)

- Upstream attaches the copy to its HD photo copies (`photos_hd`) and F12 screenshots. Those are Windows-only code (`nvn_hdphoto.cpp`, `nvn_shot.cpp`, WIC); the Linux build has no HD photo copy and no screenshot hook. The Linux copy rides on the PNG photo export, which upstream's document lists as not covered. The pixels are the same kind: the game's finished 8-bit picture.
- The 16-bit PNG is written by the Linux build's own PNG writer (`host/linux/photoexport_posix.cpp`, stored deflate, no library) instead of WIC. The conversion and the chunk code are upstream's `runtime/nvn/hdrphoto_core.h`, unchanged.
- The HDR state (is an HDR swapchain active, paper white, peak, expand) reaches the photo code through `snap_hdr_photo_state`, defined in `runtime/nvn/linux/nvn_hdr_posix.cpp`; without the renderer linked it reports "no HDR" and nothing extra is written.

## Format

16-bit RGB PNG with three chunks after IHDR:

- `cICP` 9, 16, 0, 1: BT.2020 primaries, PQ (SMPTE ST 2084), RGB, full range.
- `mDCv`: BT.2020 primaries, D65 white, mastering maximum = the HDR peak, minimum 0.0001 nits.
- `cLLi`: MaxCLL (brightest max(R,G,B) of any pixel, nits) and MaxFALL (mean of max(R,G,B)).

There is no `sRGB`, `gAMA`, `cHRM` or `iCCP` chunk. Viewers that read cICP show the file as HDR; others treat it as an untagged PQ picture, which looks washed out. **Which Linux viewers show it as HDR was not tested.**

The file is written to `<name>.hdr.png.tmp` and renamed, on the export worker thread after the normal PNG, so a failure (disk, out of memory) only skips the HDR copy: the SDR PNG, the game's photo, the save and scoring are never touched.

## Checked

`tests/platform/hdrphoto_linux_test.cpp` (ctest `hdrphoto_linux`):
- the PQ curve, roll-off and gamut conversion against values computed separately from the ST 2084 definition (PQ(203 nits) = 38055, PQ(1000) = 49271, white at paper 200 nits and expand 0.3 = 39760, sRGB 128 = 27945, all of 16 bits);
- the written file: every chunk CRC, chunk order, IHDR 16-bit RGB, the cICP bytes, mDCv peak, cLLi present, the stored-deflate Adler-32, and every decoded pixel equal to the converter's output;
- the SDR PNG is byte-identical with the HDR copy on or off; wanted-but-HDR-off writes nothing; a changed peak reaches `mDCv`.
A sample file was also decoded by Pillow and `pypng` (16-bit RGB, the expected chunk list).

**Not tested:** a real HDR swapchain on a display (no HDR display in the build environment), a real game photo, and how any viewer renders the file.
