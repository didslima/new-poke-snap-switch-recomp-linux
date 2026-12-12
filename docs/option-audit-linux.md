# Option audit: what this fork does differently from upstream v1.5.0

Date: 2026-12-11. Scope: the port of upstream Snap Recomp v1.5.0 into the Linux fork (`integration/upstream-v1.5.0`, based on `release/v1.4.0`).

## What upstream did

On 2026-12-08 upstream ran an "option audit" (their `docs/option-audit.md`, `docs/option-map.md`): it went back to the base game, dropped every option it judged excessive, broken or
untested, and cut the option map from 134 options to 67 and the in-game PC tabs from 19 to 10. Retired settings are listed in `kRetiredKeys` in their `runtime/hle/settings.cpp`:
a saved value or a `--set` for such a key **reads as unset**, so the effect is gone even though the key stays in the file. Their default picture stays Enhanced.

## What this fork does

**It does not retire anything.** That is a product decision about which extras the base game should have, and it was not part of the approved scope of this port ("do not remove Linux-specific
options just because upstream dropped them; retired settings must not break old configs"). So:

- Every row, key and default that `release/v1.4.0` had is still there and still does what it did. The Look default stays Enhanced, as upstream's audit also decided.
- Settings files load in both directions: a file written by upstream v1.5.0 (retired keys still in it, or keys from newer versions) loads here without loss, nothing is dropped or rewritten by a plain
  load, and changing one setting keeps all the other keys. Tested by `ctest -R config_compat_linux` (61 retired keys + unknown keys + a `config.json` with unknown keys).
- There is no `kRetiredKeys` list here and no "reads as unset" rule. If you want upstream's smaller menu later, that is a deliberate follow-up (add the list, hide the rows), with the photo-score
  evidence upstream gathered.

## Upstream's retired keys against this fork

61 keys. "Kept" means some code in this branch still reads the key (an F1 row, a launcher row, or the named file). "No consumer" (3 keys: `gfx_distant_scenery`, `smooth_camera`, `gfx_gpl`) means this build never had the feature behind the key, so the key is stored and ignored.

### Effects added on top of the original picture

| Key | In this fork |
| --- | --- |
| `contact_shadows` | kept: F1 row |
| `foliage_aa` | kept: F1 row |
| `leaf_translucency` | kept: F1 row |
| `soft_particles` | kept: F1 row |
| `specular_aa` | kept: F1 row |
| `gfx_pom` | kept: F1 row |
| `gfx_bounce` | kept: F1 row + launcher |
| `rt_reflect` | kept: F1 row |
| `rt_gi` | kept: F1 row |
| `rt_gi_rays` | kept: F1 row |
| `atmos_shafts` | kept: F1 row |
| `atmos_fog` | kept: F1 row |
| `atmos_exposure` | kept: F1 row |
| `atmos_bloom` | kept: F1 row |
| `atmos_clouds` | kept: F1 row |
| `atmos_sky` | kept: F1 row |
| `water_ssr` | kept: F1 row |
| `water_caustics` | kept: F1 row |
| `water_foam` | kept: F1 row |
| `water_ocean` | kept: F1 row |
| `gfx_bokeh_dof` | kept: F1 row |
| `gfx_motion_blur` | kept: F1 row |
| `look` | kept: F1 row |
| `look_intensity` | kept: F1 row |
| `gfx_hdr_expand` | kept: F1 row |

### Switches for the game's own passes, and tuning rows that only reached the photo-select screen

| Key | In this fork |
| --- | --- |
| `gfx_pass_bloom` | kept: F1 row + launcher |
| `gfx_pass_dof` | kept: F1 row + launcher |
| `gfx_pass_grain` | kept: F1 row |
| `gfx_pass_aberration` | kept: F1 row |
| `ssao_quality` | kept: F1 row + launcher |
| `gfx_ssao_samples` | kept: F1 row + launcher |
| `gfx_ssao_hbao` | kept: F1 row + launcher |
| `gfx_lod_bias` | kept: F1 row + launcher |

### View distance

| Key | In this fork |
| --- | --- |
| `gfx_distant_scenery` | **no consumer in this build** (inert; the key is still stored) |
| `gfx_lod_dist` | kept: F1 row |
| `gfx_lod_force0` | kept: F1 row |
| `gfx_draw_dist` | kept: F1 row |
| `gfx_full_rate_anim` | kept: F1 row |

### Frame presentation experiments

| Key | In this fork |
| --- | --- |
| `frame_generation` | kept: F1 row + launcher |
| `smooth_camera` | **no consumer in this build** (inert; the key is still stored) |
| `gfx_gpl` | **no consumer in this build** (inert; the key is still stored) |
| `ui_smooth` | kept: F1 row |

### Gameplay changes

| Key | In this fork |
| --- | --- |
| `neo_speed` | kept: F1 row |
| `film` | kept: F1 row |
| `skip_cutscenes` | kept: F1 row |
| `shiny` | kept: F1 row |
| `spawn_rand` | kept: F1 row |
| `spawn_seed` | kept: F1 row |
| `freecam` | kept: F1 row |
| `freecam_freeze` | kept: F1 row |

### Photo extras, audio and aim tuning

| Key | In this fork |
| --- | --- |
| `hires_photos` | kept: F1 row |
| `hdr_photos` | kept: F1 row |
| `audio_resampler` | kept: F1 row |
| `audio_range` | kept: F1 row |
| `stick_curve` | kept: read by `runtime/hle/settings.cpp` |
| `stick_deadzone` | kept: read by `runtime/hle/settings.cpp` |
| `gyro_smooth` | kept: read by `runtime/hle/settings.cpp` |
| `gyro_dead` | kept: read by `runtime/hle/settings.cpp` |
| `gyro_avg` | kept: read by `runtime/hle/settings.cpp` |
| `raw_mouse` | kept: read by `runtime/hle/settings.cpp` |
| `mouse_window_ms` | kept: read by `runtime/hle/settings.cpp` |

## Differences from upstream that this port introduces on purpose

| Item | Upstream v1.5.0 | This fork |
| --- | --- | --- |
| Shadow resolution row (`gfx_shadow_res`) | 1024 (game), 2048, 4096 | 512 to 8192; the Quality presets use 8192. Kept from v1.4.0 (`docs/hd-shadows.md`). |
| Shadow distance row (`gfx_shadow_dist`) | 1x, 2x, 4x | 1x to 16x; the Quality presets use 8x. |
| Lighting row | Original / Enhanced, default Original | same, and Maximum is kept. |
| Photo scoring wording | "scoring is untouched" | removed: the shadow changes do alter shadow pixels in a photo and whether scores change was not measured (`docs/hd-shadows.md`). |
| HDR photo copies | key `hdr_photos` retired; `--hdr-photos` and `SNAP_HDR_PHOTOS` only | a Photos row (`hdr_photos`) as well, because the Linux PNG export has no other way to turn it on from the menu; the flag still works. |
| Save backups | made at every start (default 10 kept) | now also on Linux, where there were none (`docs/save-backups.md`). |
| Profile backups to a sync folder | launcher "Backups" page | `--backup*` flags and `--backups` command (+ `config`) only (`docs/sync-backups.md`). |
| Mod pack order and conflicts | launcher page, F1 list, thumbnails, `--mods` | `--mods` only, and this build does not apply packs (`docs/mods.md`). |
| Crash resume | notice, report, backup offer, resume past the menus | the notice, the crash file and the damaged-save check; no resume (`docs/crash-resume.md`). |
| Shader prebuild pool | `--shader-workers` | not ported (stop condition, see the integration report). |
| `gfx_gpl` pipeline libraries | row + `--gpl` | not ported. |

## How to re-check

`ctest -R "config_compat_linux|cli_flags_linux|cli_precedence_linux"`. The table above was produced by comparing upstream's `kRetiredKeys` (tag v1.5.0) with the keys that `runtime/ui/ui_options.cpp`,
`runtime/hle/settings.cpp` (`kEnvKeys`) and `host/launcher_ui.cpp` use in this branch.
