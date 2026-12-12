# What has been checked, and how

Linux x86_64 only. This page keeps five kinds of evidence apart, because they are not worth the same. It describes the state of `integration/upstream-v1.5.0` (PR #3, not merged); nothing here has been released.

| Kind | Meaning |
| --- | --- |
| **Automated test** | A `ctest` target that checks the behavior with synthetic inputs. Runs in the development container and in the CI recipe. |
| **CI recipe, run locally** | The steps of `.github/workflows/ci.yml` run by hand from a clean clone in an Ubuntu 24.04 container ([ci.md](ci.md)). This is **not** a GitHub Actions run. |
| **Workflow structure test** | A Python test that parses a workflow file and checks pinned actions, permissions, secrets and triggers. It does not execute the workflow. |
| **Not run on GitHub** | Nothing has executed `ci.yml` or `release.yml` on GitHub: no first-run problems (caches, permissions, rate limits, the schema URL) have been seen. |
| **Manual validation** | A person played the AppImage. |

## By area

| Area | Automated tests | CI recipe, local | Manual (gameplay) | Not covered / limits |
| --- | --- | --- | --- | --- |
| Runtime, HLE, audio, input, launcher command line | yes (`ctest`, 64 tests in the CI recipe) | yes, Ubuntu 24.04, clang 20 | the AppImage from commit `d35502e` was played | no GPU, shader or gameplay checks in CI |
| Mouse look | `hid_linux` tests | yes | **validated by hand** on the `d35502e` AppImage | later AppImages not replayed yet |
| `prepare-inputs` | yes (synthetic inputs, 10 tests; SHA-256 vectors) | yes | not played | real game dump only checked by a scratch simulation of the launcher |
| RecompLauncher manifest and `AppRun` | yes (manifest checked against the pinned upstream schema, hash-checked) | yes (the schema is required in CI) | **not run under the real RecompLauncher** | needs a human with the real launcher |
| Updater (check, verify, apply, rollback) | yes: 836 unit checks (also under ASan/UBSan), 20 end-to-end tests with real `curl` and OpenSSL-signed releases | yes | not run against a real GitHub release | no release has been published; the embedded key slots are **empty**, so no update can verify yet |
| Release signing and verification | yes: RFC 8032 vectors, OpenSSL interoperability, tamper and wrong-tag cases, 21 mutations | yes | not run with a production key | production key not generated |
| `release.yml` | structure test, plus `bash -n` of every script block | not executed | not run on GitHub; it cannot be dispatched here until it is on `main` | first run: the rehearsal with a disposable key in a throw-away repository ([release-signing-setup.md](release-signing-setup.md)) |
| `ci.yml` | structure test, and the recipe by hand | yes (above) | not run on GitHub | actionlint was not available, so no linter has read either workflow |
| AppImage build | version-name guard only | not part of CI (needs the game's generated code) | built locally | the RC AppImage has not been built from the final commit |
| Rendering, shaders, saves in a real game | not in CI | no | partly (the `d35502e` AppImage) | each release needs the manual pass in [release-process.md](release-process.md) |

## Known test failures

Four tests fail in CI by design and are listed with their reasons in `tests/ci/known_failures.txt` and [ci.md](ci.md): `audio_core_linux`, `launcher_config_linux`, `source_classification` (all three fail at the baseline) and `hle_core_linux` (CI only, it needs the real generated stub table). `audio_sdl3_linux` was flaky because of a race in the test and is fixed. `tls_host_fibers_plain` and `_ssp` failed with clang 14 and 18 until commit `8461e63` because of how the test was written (not the product) and now pass with clang 14.0.0, 18.1.3, 20.1.2 and 21.1.8, alone and in repeated parallel `ctest` runs, with the stale-address demonstration firing on all four and five deliberate thread-local bugs detected on all four ([ci.md](ci.md)). That round ran in local containers and did not use the judge script. The full suite does **not** pass on clang 14 (7 failures: the four above and three tests that need `__builtin_elementwise_*`); on clang 18, 20 and 21 only the four known tests fail. `hle_core_linux` failed in those scratch clones because they used the placeholder stub table. Neither workflow has run on GitHub: all of this is local container evidence.
