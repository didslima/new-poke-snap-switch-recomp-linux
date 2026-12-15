# Cross-platform build scaffolding (docs/linux-port.md).
#
# The Windows game is built by host/build_snap.py; nothing here replaces it. This project exists so that the sources that are already
# portable can be compiled on Linux, and so that the shared / Windows / Linux split of the sources is explicit and checked.
# On Linux it also builds the host runtime (OS layer, runner, HLE, audio, NVN to Vulkan, SDL3 window) and its tests. Running the game on it is
# experimental and opt-in; docs/linux-port.md ("Current state") says what was and was not checked.
cmake_minimum_required(VERSION 3.20)
project(snap_recomp LANGUAGES C CXX)

# The runtime uses clang builtins (__builtin_bitreverse64, ...) and clang's C-in-C++ spellings; the Windows build is clang too.
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
  message(FATAL_ERROR "clang is required (configure with -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++); found ${CMAKE_C_COMPILER_ID}/${CMAKE_CXX_COMPILER_ID}")
endif()

include(CTest)
include(cmake/sources.cmake)
snap_load_source_manifest("${PROJECT_SOURCE_DIR}/cmake/source_manifest.txt")
snap_select_sources(linux SNAP_LINUX_SOURCES)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

if(UNIX AND NOT APPLE)
  find_package(Vulkan REQUIRED)   # headers only: runtime/nvn includes <vulkan/vulkan.h>
  option(SNAP_ENABLE_SDL3 "Enable SDL3 input backend on Linux when SDL3 is available" ON)
  option(SNAP_RELEASE_BUILD "Build portable Linux release binary (XDG cache dir, no baked repo harness path)" OFF)
  set(SNAP_VERSION "" CACHE STRING "Upstream version string baked into Linux runner (--version)")
  set(SNAP_LINUX_PORT_VERSION "1.5.0-linux.1" CACHE STRING "Linux port/AppImage package version shown in GUI launcher")
  set(SNAP_HAVE_SDL3 FALSE)
  if(SNAP_ENABLE_SDL3)
    find_package(SDL3 CONFIG QUIET)
    if(TARGET SDL3::SDL3)
      set(SNAP_HAVE_SDL3 TRUE)
    endif()
  endif()

  # Compiles every source the manifest calls shared or linux with the settings of host/build_snap.py (-march=x86-64-v3, no
  # strict aliasing, warnings off as there). A shared file that stops compiling on Linux fails this target.
  add_library(snap_portable_objects OBJECT ${SNAP_LINUX_SOURCES})
  target_include_directories(snap_portable_objects PRIVATE
    runtime host runtime/nvn runtime/ui runtime/ui/third_party/imgui runtime/hle runtime/fx/ocean_fft
    third_party/FidelityFX third_party/FidelityFX/sdk/include third_party/FidelityFX/sdk/src/backends/shared)
  target_compile_features(snap_portable_objects PRIVATE cxx_std_20)
  target_compile_definitions(snap_portable_objects PRIVATE FFX_GCC=1)
  target_compile_options(snap_portable_objects PRIVATE -w -march=x86-64-v3 -fno-strict-aliasing)
  target_link_libraries(snap_portable_objects PRIVATE Vulkan::Headers)
  if(SNAP_HAVE_SDL3)
    target_compile_definitions(snap_portable_objects PRIVATE HLE_WITH_SDL3)
    target_link_libraries(snap_portable_objects PRIVATE SDL3::SDL3)
  endif()
  set(SNAP_SHADER_HARNESS_DLL "${PROJECT_SOURCE_DIR}/tools/shader_harness/bin/Release/net10.0/ShaderHarness.dll")
  if(NOT SNAP_RELEASE_BUILD AND EXISTS "${SNAP_SHADER_HARNESS_DLL}")
    target_compile_definitions(snap_portable_objects PRIVATE NVN_HARNESS_DLL="${SNAP_SHADER_HARNESS_DLL}")
  endif()
  set_target_properties(snap_portable_objects PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
  set_source_files_properties(runtime/fma.c PROPERTIES COMPILE_OPTIONS "-mfma")

  add_test(NAME portable_sources_compile
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target snap_portable_objects)

  add_executable(snap_json_lite_test tests/platform/json_lite_test.cpp)
  target_include_directories(snap_json_lite_test PRIVATE runtime/hle)
  target_compile_features(snap_json_lite_test PRIVATE cxx_std_20)
  add_test(NAME json_lite COMMAND snap_json_lite_test)

  add_executable(snap_pipe_policy_test tests/nvn/pipe_policy_test.cpp)
  target_include_directories(snap_pipe_policy_test PRIVATE runtime/nvn runtime/hle)
  target_compile_features(snap_pipe_policy_test PRIVATE cxx_std_20)
  add_test(NAME pipe_policy COMMAND snap_pipe_policy_test)

  # HDR photo copies: the pure conversion (runtime/nvn/hdrphoto_core.h) and the Linux writer that puts <name>.hdr.png beside the SDR PNG.
  add_executable(snap_hdrphoto_linux_test tests/platform/hdrphoto_linux_test.cpp host/linux/photoexport_posix.cpp)
  target_include_directories(snap_hdrphoto_linux_test PRIVATE host)
  target_compile_features(snap_hdrphoto_linux_test PRIVATE cxx_std_20)
  add_test(NAME hdrphoto_linux COMMAND snap_hdrphoto_linux_test)

  # The neutral OS interface with the POSIX headers included first (the R_OK macro collision of stage 2) and the HostCtx layout contract.
  add_executable(snap_os_posix_header_test tests/platform/os_posix_header_test.cpp)
  target_include_directories(snap_os_posix_header_test PRIVATE runtime)
  target_compile_features(snap_os_posix_header_test PRIVATE cxx_std_20)
  add_test(NAME os_posix_header COMMAND snap_os_posix_header_test)

  # Stage 3, part A: the System V context switch, tested alone (no scheduler, no guest, no GPU). The source is named here, not globbed.
  find_package(Threads REQUIRED)
  add_executable(snap_ctx_sysv_test tests/platform/ctx_sysv_test.cpp runtime/os/linux/os_ctx_sysv.cpp)
  target_include_directories(snap_ctx_sysv_test PRIVATE runtime runtime/os)
  target_compile_features(snap_ctx_sysv_test PRIVATE cxx_std_20)
  target_compile_options(snap_ctx_sysv_test PRIVATE -O2 -g -fno-omit-frame-pointer -fno-strict-aliasing)
  target_link_libraries(snap_ctx_sysv_test PRIVATE Threads::Threads)
  add_test(NAME ctx_sysv COMMAND snap_ctx_sysv_test)
  add_test(NAME ctx_sysv_repeat COMMAND snap_ctx_sysv_test --repeat 30)
  set_tests_properties(ctx_sysv ctx_sysv_repeat PROPERTIES TIMEOUT 300)

  # Stage 3, part B: the OS layer on the POSIX host primitives and the System V context switch. The OS-layer sources are the manifest's
  # shared and linux files under runtime/os (nothing is globbed), minus the two that no OS test needs (the ABI table and the cheat heap).
  set(SNAP_OS_LAYER_SOURCES ${SNAP_LINUX_SOURCES})
  list(FILTER SNAP_OS_LAYER_SOURCES INCLUDE REGEX "^runtime/os/")
  list(FILTER SNAP_OS_LAYER_SOURCES EXCLUDE REGEX "/(abi|cheat_heap)\\.cpp$")
  function(snap_os_test target)
    add_executable(${target} ${ARGN})
    target_include_directories(${target} PRIVATE runtime runtime/os)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_options(${target} PRIVATE -O2 -g -fno-strict-aliasing -march=x86-64-v3)
    target_link_libraries(${target} PRIVATE Threads::Threads)
  endfunction()

  # the POSIX host primitives alone (threads, clocks, virtual memory, profiling): no scheduler, no guest
  snap_os_test(snap_os_host_test tests/platform/os_host_test.cpp runtime/os/linux/os_host_posix.cpp)
  add_test(NAME os_host COMMAND snap_os_host_test)
  add_test(NAME os_host_repeat COMMAND snap_os_host_test --repeat 20)

  # SNAP_PERF CSV profiler (runtime/os/perf.cpp): first-frame deadlock regression and concurrent event/frame/sampler thread safety
  snap_os_test(snap_perf_linux_test tests/platform/perf_linux_test.cpp runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  add_test(NAME perf_linux COMMAND snap_perf_linux_test)
  set_tests_properties(perf_linux PROPERTIES TIMEOUT 60)

  # save states are off: the real OS layer with runtime/os/linux/os_state_off.cpp
  snap_os_test(snap_os_state_off_test tests/platform/os_state_off_test.cpp ${SNAP_OS_LAYER_SOURCES})
  add_test(NAME os_state_off COMMAND snap_os_state_off_test)

  # the scheduler, threads, fibers, sync objects and the VAMM/heap, as tests/os/os_test.cpp has always tested them, on the Linux sources
  snap_os_test(snap_os_test tests/os/os_test.cpp ${SNAP_OS_LAYER_SOURCES})
  add_test(NAME os_scheduler COMMAND snap_os_test)
  add_test(NAME os_scheduler_vamm_fault COMMAND ${CMAKE_COMMAND} -E env SNAP_FAULT_VAMM=0:7 OS_TEST_ONLY=vamm $<TARGET_FILE:snap_os_test>)
  add_test(NAME os_scheduler_sync_full COMMAND ${CMAKE_COMMAND} -E env SNAP_SYNC_FULL=1 $<TARGET_FILE:snap_os_test>)
  set_tests_properties(os_host_repeat os_scheduler os_scheduler_vamm_fault os_scheduler_sync_full os_state_off PROPERTIES TIMEOUT 600)

  # Stage 4a: the shared guest TLS module (runtime/hle/guest_tls.h, header only) on buffers the test owns: no loader, no OS layer, no threads.
  # Built twice: plain (C++20) and, when the compiler can, with AddressSanitizer + UBSan, which turns a write outside a block into a failure.
  add_executable(snap_guest_tls_test tests/platform/guest_tls_test.cpp)
  target_include_directories(snap_guest_tls_test PRIVATE runtime/hle)
  target_compile_features(snap_guest_tls_test PRIVATE cxx_std_20)
  target_compile_options(snap_guest_tls_test PRIVATE -Wall -Wextra -O2)
  add_test(NAME guest_tls COMMAND snap_guest_tls_test)
  include(CheckCXXSourceCompiles)
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=address,undefined")
  set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=address,undefined")
  check_cxx_source_compiles("int main() { return 0; }" SNAP_HAVE_ASAN_UBSAN)
  unset(CMAKE_REQUIRED_FLAGS)
  unset(CMAKE_REQUIRED_LINK_OPTIONS)
  if(SNAP_HAVE_ASAN_UBSAN)
    add_executable(snap_guest_tls_test_san tests/platform/guest_tls_test.cpp)
    target_include_directories(snap_guest_tls_test_san PRIVATE runtime/hle)
    target_compile_features(snap_guest_tls_test_san PRIVATE cxx_std_20)
    target_compile_options(snap_guest_tls_test_san PRIVATE -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(snap_guest_tls_test_san PRIVATE -fsanitize=address,undefined)
    add_test(NAME guest_tls_sanitized COMMAND snap_guest_tls_test_san)
  endif()

  # Stage 4b: guest TLS blocks (runtime/os/guest_tls_block.cpp), in three layers. None needs the game, a GPU or a window.
  #   guest_tls_block   the module alone: lazy one-time capture (also racing), block memory and rollback through the memory seam, ownership
  #   guest_tls_os      the hooks inside the real OS layer: guest threads, fibers, the order of hook, tpidr and entry, release at thread exit
  #   guest_tls_loader  host/loader.cpp as compiled on Linux, with a stand-in main module: new_thread, init_guest_tls, the hook binding through
  #                     the loader's thunk dispatch
  snap_os_test(snap_guest_tls_block_test tests/platform/guest_tls_block_test.cpp runtime/os/guest_tls_block.cpp runtime/os/linux/os_host_posix.cpp)
  add_test(NAME guest_tls_block COMMAND snap_guest_tls_block_test)
  snap_os_test(snap_guest_tls_os_test tests/platform/guest_tls_os_test.cpp ${SNAP_OS_LAYER_SOURCES})
  add_test(NAME guest_tls_os COMMAND snap_guest_tls_os_test)
  snap_os_test(snap_guest_tls_loader_test tests/platform/guest_tls_loader_test.cpp tests/platform/loader_test_stubs.cpp host/loader.cpp host/elf_check.cpp host/guest_tls_hooks.cpp
               runtime/os/guest_tls_block.cpp runtime/os/linux/os_host_posix.cpp)
  target_include_directories(snap_guest_tls_loader_test PRIVATE host)
  target_compile_options(snap_guest_tls_loader_test PRIVATE -w)
  add_test(NAME guest_tls_loader COMMAND snap_guest_tls_loader_test)
  set_tests_properties(guest_tls_block guest_tls_os guest_tls_loader PROPERTIES TIMEOUT 300)

  snap_os_test(snap_guest_tls_lifecycle_test tests/platform/guest_tls_lifecycle_test.cpp ${SNAP_OS_LAYER_SOURCES})
  add_test(NAME guest_tls_lifecycle COMMAND snap_guest_tls_lifecycle_test)
  set_tests_properties(guest_tls_lifecycle PROPERTIES TIMEOUT 300)

  # Stage 4c: host and guest TLS across fibers that change host threads, with the real loader dispatch and the real OS layer. Built three ways:
  # optimised, unoptimised, and with stack protectors in every function (the canary at %fs:0x28 must survive a fiber changing threads).
  set(SNAP_TLS_FIBER_SOURCES tests/platform/loader_test_stubs.cpp host/loader.cpp host/elf_check.cpp host/guest_tls_hooks.cpp ${SNAP_OS_LAYER_SOURCES})
  foreach(variant plain O0 ssp)
    snap_os_test(snap_tls_host_fibers_${variant} tests/platform/tls_host_fibers_test.cpp ${SNAP_TLS_FIBER_SOURCES})
    target_include_directories(snap_tls_host_fibers_${variant} PRIVATE host)
    target_compile_options(snap_tls_host_fibers_${variant} PRIVATE -w)
    if(variant STREQUAL "O0")
      target_compile_options(snap_tls_host_fibers_${variant} PRIVATE -O0)
    elseif(variant STREQUAL "ssp")
      target_compile_options(snap_tls_host_fibers_${variant} PRIVATE -fstack-protector-all)
    endif()
    add_test(NAME tls_host_fibers_${variant} COMMAND snap_tls_host_fibers_${variant})
    set_tests_properties(tls_host_fibers_${variant} PROPERTIES TIMEOUT 300)
  endforeach()
  if(SNAP_HAVE_ASAN_UBSAN)   # a double release, a write outside a block or a leak in the registry is a failure here
    add_executable(snap_guest_tls_block_test_san tests/platform/guest_tls_block_test.cpp runtime/os/guest_tls_block.cpp runtime/os/linux/os_host_posix.cpp)
    target_include_directories(snap_guest_tls_block_test_san PRIVATE runtime runtime/os)
    target_compile_features(snap_guest_tls_block_test_san PRIVATE cxx_std_20)
    target_compile_options(snap_guest_tls_block_test_san PRIVATE -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
    target_link_options(snap_guest_tls_block_test_san PRIVATE -fsanitize=address,undefined)
    target_link_libraries(snap_guest_tls_block_test_san PRIVATE Threads::Threads)
    add_test(NAME guest_tls_block_sanitized COMMAND snap_guest_tls_block_test_san)
    set_tests_properties(guest_tls_block_sanitized PROPERTIES TIMEOUT 300)
  endif()
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=thread")
  set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=thread")
  check_cxx_source_compiles("int main() { return 0; }" SNAP_HAVE_TSAN)
  unset(CMAKE_REQUIRED_FLAGS)
  unset(CMAKE_REQUIRED_LINK_OPTIONS)
  if(SNAP_HAVE_TSAN)   # the capture and the registry are shared between threads: a data race is a failure here
    add_executable(snap_guest_tls_block_test_tsan tests/platform/guest_tls_block_test.cpp runtime/os/guest_tls_block.cpp runtime/os/linux/os_host_posix.cpp)
    target_include_directories(snap_guest_tls_block_test_tsan PRIVATE runtime runtime/os)
    target_compile_features(snap_guest_tls_block_test_tsan PRIVATE cxx_std_20)
    target_compile_options(snap_guest_tls_block_test_tsan PRIVATE -O1 -g -fsanitize=thread)
    target_link_options(snap_guest_tls_block_test_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(snap_guest_tls_block_test_tsan PRIVATE Threads::Threads)
    add_test(NAME guest_tls_block_tsan COMMAND snap_guest_tls_block_test_tsan)
    set_tests_properties(guest_tls_block_tsan PROPERTIES TIMEOUT 300)
  endif()

  # Stage 5a: os_current_cpu() across fibers/host threads, and portable host/hooks.cpp on Linux.
  snap_os_test(snap_os_current_cpu_test tests/platform/os_current_cpu_test.cpp ${SNAP_TLS_FIBER_SOURCES})
  target_include_directories(snap_os_current_cpu_test PRIVATE host)
  target_compile_options(snap_os_current_cpu_test PRIVATE -w)
  add_test(NAME os_current_cpu COMMAND snap_os_current_cpu_test)

  snap_os_test(snap_hooks_linux_test tests/platform/hooks_linux_test.cpp tests/platform/loader_test_stubs.cpp
               host/hooks.cpp host/linux/hooks_mods_stub.cpp host/mods/photoexport.cpp host/linux/photoexport_posix.cpp
               host/loader.cpp host/elf_check.cpp
               ${SNAP_OS_LAYER_SOURCES})
  target_include_directories(snap_hooks_linux_test PRIVATE host)
  target_compile_options(snap_hooks_linux_test PRIVATE -w)
  add_test(NAME hooks_linux COMMAND ${CMAKE_COMMAND} -E env SNAP_MEMLOG=1 $<TARGET_FILE:snap_hooks_linux_test>)

  # Stage 5b/5c/5d-b1/5d-b2: Linux runner, signal handling, preflight, and optional AOT loader integration.
  set(SNAP_AOT_MAIN_LIB "${PROJECT_SOURCE_DIR}/build/linux-aot-abi3/main/lib/libsnap_main.a" CACHE FILEPATH "Linux AOT libsnap_main.a")
  set(SNAP_AOT_SDK_LIB "${PROJECT_SOURCE_DIR}/build/linux-aot-abi3/sdk/lib/libsnap_sdk.a" CACHE FILEPATH "Linux AOT libsnap_sdk.a")
  # The self-updater (docs/updates.md): release metadata, signature and checksum verification (vendored Monocypher, third_party/monocypher), curl download,
  # atomic AppImage replacement. Nothing in it runs unless the user asks (update-check, update-apply, update-rollback).
  set(SNAP_LINUX_UPDATER_SOURCES
    host/linux/update_cli_linux.cpp
    runtime/updater/version.cpp runtime/updater/sums.cpp runtime/updater/verify.cpp runtime/updater/release.cpp
    runtime/updater/fetch.cpp runtime/updater/install.cpp runtime/updater/updater.cpp
    third_party/monocypher/monocypher.c third_party/monocypher/monocypher-ed25519.c)
  set(SNAP_LINUX_RUNNER_SOURCES
    host/linux/boot_linux.cpp host/linux/runner_linux.cpp host/linux/crash_linux.cpp
    host/linux/preflight_linux.cpp host/elf_check.cpp
    host/linux/prepare_inputs_linux.cpp runtime/util/sha256.cpp
    ${SNAP_LINUX_UPDATER_SOURCES})
  set(SNAP_LINUX_HLE_CORE_SOURCES
    runtime/hle/overrides.cpp runtime/hle/hle_config.cpp runtime/hle/settings.cpp
    runtime/hle/fs.cpp runtime/hle/fs_core.cpp
    runtime/hle/hid.cpp runtime/hle/input_core.cpp runtime/hle/freecam.cpp
    runtime/hle/profiles.cpp
    runtime/hle/services_sys.cpp runtime/hle/services_net.cpp
    runtime/hle/access.cpp runtime/hle/btn_icons.cpp
    runtime/hle/linux/hle_host_posix.cpp runtime/hle/linux/input_backend_sdl3.cpp
    generated/unimplemented.cpp)

  # Whole-save backups, save import/export and the zip reader. These files carry the Windows branch too (#ifdef _WIN32, which is why the
  # manifest classes them "windows"); the POSIX branches use the same flock as the game (hle_host_posix.cpp try_acquire_save_lock) and fsync.
  # The `--mods` command: pack order and conflicts (the pack loader itself, runtime/mods/mods.cpp, is Windows-only; this reads and writes mods.json only).
  set(SNAP_LINUX_MODS_SOURCES host/linux/mods_cli_linux.cpp runtime/mods/mods_core.cpp)
  set(SNAP_LINUX_SAVE_SOURCES host/linux/backups_linux.cpp host/linux/session_linux.cpp runtime/hle/save_backup.cpp runtime/hle/save_port.cpp runtime/hle/sync_backup.cpp runtime/hle/zip_read.cpp)

  set(SNAP_LINUX_AUDIO_SOURCES
    host/abi_audio.cpp
    runtime/audio/audio_out.cpp
    runtime/audio/audio_null.cpp
    runtime/audio/linux/audio_host_posix.cpp
    runtime/audio/linux/audio_sdl3.cpp)

  if(EXISTS "${SNAP_AOT_MAIN_LIB}" AND EXISTS "${SNAP_AOT_SDK_LIB}")
    snap_os_test(snap_boot_linux ${SNAP_LINUX_RUNNER_SOURCES}
                 host/linux/init_linux.cpp host/linux/hooks_mods_stub.cpp host/linux/window_sdl3.cpp
                 host/loader.cpp host/hooks.cpp host/guest_tls_hooks.cpp host/mods/drpfast.cpp host/mods/uipace.cpp host/mods/ride_mouse_cam.cpp
                 host/mods/photoexport.cpp host/linux/photoexport_posix.cpp
                 ${SNAP_LINUX_SAVE_SOURCES} ${SNAP_LINUX_MODS_SOURCES}
                 host/abi_audio.cpp runtime/audio/linux/audio_sdl3.cpp runtime/hle/linux/input_backend_sdl3.cpp
                 generated/unimplemented.cpp generated/boot/nvn_bridge.cpp)
    target_compile_definitions(snap_boot_linux PRIVATE SNAP_LINUX_HAS_AOT=1)
    if(SNAP_RELEASE_BUILD)
      target_compile_definitions(snap_boot_linux PRIVATE SNAP_RELEASE_BUILD=1)
      target_compile_options(snap_boot_linux PRIVATE -ffile-prefix-map=${PROJECT_SOURCE_DIR}=.)
    endif()
    if(NOT "${SNAP_VERSION}" STREQUAL "")
      target_compile_definitions(snap_boot_linux PRIVATE SNAP_VERSION="${SNAP_VERSION}")
    endif()
    if(NOT "${SNAP_LINUX_PORT_VERSION}" STREQUAL "")
      target_compile_definitions(snap_boot_linux PRIVATE SNAP_LINUX_PORT_VERSION="${SNAP_LINUX_PORT_VERSION}")
    endif()
    target_compile_options(snap_boot_linux PRIVATE -w)
    target_link_options(snap_boot_linux PRIVATE -Wl,-u,snap_runtime_abi_3)
    target_link_libraries(snap_boot_linux PRIVATE snap_nvn_renderer_linux "${SNAP_AOT_MAIN_LIB}" "${SNAP_AOT_SDK_LIB}")
    add_test(NAME init_linux_real
      COMMAND ${CMAKE_COMMAND} -E env
              "HOME=${CMAKE_BINARY_DIR}/test_init_real/home"
              "XDG_CONFIG_HOME=${CMAKE_BINARY_DIR}/test_init_real/xdg_cfg"
              "XDG_DATA_HOME=${CMAKE_BINARY_DIR}/test_init_real/xdg_data"
              "SNAP_HLE_CONFIG=${CMAKE_BINARY_DIR}/test_init_real/hle.json"
              "SNAP_ROMFS=${CMAKE_BINARY_DIR}/test_init_real/romfs"
              "SNAP_SAVE_DIR=${CMAKE_BINARY_DIR}/test_init_real/save"
              "SNAP_SAVE_ROOT=${CMAKE_BINARY_DIR}/test_init_real/save"
              $<TARGET_FILE:snap_boot_linux> init
              --main "${PROJECT_SOURCE_DIR}/build/linux-aot/elf/main.elf"
              --sdk "${PROJECT_SOURCE_DIR}/build/linux-aot/elf/sdk.elf"
              --main-lib "${SNAP_AOT_MAIN_LIB}"
              --sdk-lib "${SNAP_AOT_SDK_LIB}")
  else()
    snap_os_test(snap_boot_linux ${SNAP_LINUX_RUNNER_SOURCES} runtime/os/linux/os_host_posix.cpp)
  endif()
  target_include_directories(snap_boot_linux PRIVATE host)

  snap_os_test(snap_boot_linux_test tests/platform/boot_linux_test.cpp host/linux/runner_linux.cpp host/linux/crash_linux.cpp
               host/linux/preflight_linux.cpp host/elf_check.cpp runtime/os/linux/os_host_posix.cpp
               host/linux/prepare_inputs_linux.cpp runtime/util/sha256.cpp ${SNAP_LINUX_UPDATER_SOURCES})
  target_include_directories(snap_boot_linux_test PRIVATE host)
  add_test(NAME boot_linux COMMAND snap_boot_linux_test)
  add_test(NAME boot_linux_help COMMAND snap_boot_linux --help)

  snap_os_test(snap_init_linux_test tests/platform/init_linux_test.cpp
               host/linux/init_linux.cpp host/linux/crash_linux.cpp host/linux/preflight_linux.cpp
               host/linux/hooks_mods_stub.cpp host/linux/window_sdl3.cpp
               host/loader.cpp host/elf_check.cpp host/hooks.cpp
               host/guest_tls_hooks.cpp host/mods/drpfast.cpp host/mods/uipace.cpp
               host/mods/photoexport.cpp host/linux/photoexport_posix.cpp
               ${SNAP_LINUX_SAVE_SOURCES}
               host/abi_audio.cpp generated/unimplemented.cpp generated/boot/nvn_bridge.cpp)
  target_include_directories(snap_init_linux_test PRIVATE host)
  target_compile_options(snap_init_linux_test PRIVATE -w)
  target_link_libraries(snap_init_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME init_linux COMMAND snap_init_linux_test)

  # The session marker over the runner's whole lifecycle (docs/crash-resume.md): the runner is compiled here WITH the AOT code path (SNAP_LINUX_HAS_AOT) against
  # synthetic ELFs, so `run --stop-after-init`, a refused `run`, a loader::load() failure and the signal cases are the real code. The two archives only have to
  # pass the preflight archive check (tests/platform/session_abi_*.c); they are never linked.
  add_library(snap_session_abi_main STATIC tests/platform/session_abi_main.c)
  add_library(snap_session_abi_sdk STATIC tests/platform/session_abi_sdk.c)
  snap_os_test(snap_session_lifecycle_linux_test tests/platform/session_lifecycle_linux_test.cpp
               host/linux/runner_linux.cpp host/linux/preflight_linux.cpp host/elf_check.cpp host/linux/prepare_inputs_linux.cpp runtime/util/sha256.cpp ${SNAP_LINUX_UPDATER_SOURCES}
               host/linux/init_linux.cpp host/linux/crash_linux.cpp host/linux/hooks_mods_stub.cpp host/linux/window_sdl3.cpp
               host/loader.cpp host/hooks.cpp host/guest_tls_hooks.cpp host/mods/drpfast.cpp host/mods/uipace.cpp
               host/mods/photoexport.cpp host/linux/photoexport_posix.cpp
               ${SNAP_LINUX_SAVE_SOURCES}
               host/abi_audio.cpp generated/unimplemented.cpp generated/boot/nvn_bridge.cpp)
  target_compile_definitions(snap_session_lifecycle_linux_test PRIVATE SNAP_LINUX_HAS_AOT=1)
  target_include_directories(snap_session_lifecycle_linux_test PRIVATE host)
  target_compile_options(snap_session_lifecycle_linux_test PRIVATE -w)
  target_link_libraries(snap_session_lifecycle_linux_test PRIVATE snap_nvn_renderer_linux)
  add_dependencies(snap_session_lifecycle_linux_test snap_session_abi_main snap_session_abi_sdk)
  add_test(NAME session_lifecycle_linux
    COMMAND snap_session_lifecycle_linux_test $<TARGET_FILE:snap_session_abi_main> $<TARGET_FILE:snap_session_abi_sdk>)

  # Mod pack order and conflicts (runtime/mods/mods_core.cpp): upstream's own test bodies, plus the Linux `--mods` command.
  add_executable(snap_mods_linux_test tests/mods/mods_tests.cpp runtime/mods/mods_core.cpp runtime/hle/zip_read.cpp)
  target_include_directories(snap_mods_linux_test PRIVATE runtime)
  target_compile_features(snap_mods_linux_test PRIVATE cxx_std_20)   # clang 14 (Ubuntu 22.04) defaults to C++14
  target_compile_options(snap_mods_linux_test PRIVATE -w)
  add_test(NAME mods_linux COMMAND snap_mods_linux_test)
  snap_os_test(snap_mods_cli_linux_test tests/platform/mods_cli_linux_test.cpp ${SNAP_LINUX_MODS_SOURCES} runtime/hle/zip_read.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_include_directories(snap_mods_cli_linux_test PRIVATE host runtime)
  target_compile_options(snap_mods_cli_linux_test PRIVATE -w)
  add_test(NAME mods_cli_linux COMMAND snap_mods_cli_linux_test)

  # Player command-line flags (host/cli_flags.h), shared with the Windows launcher; header-only.
  add_executable(snap_cli_flags_linux_test tests/hle/cli_flags_test.cpp)
  target_include_directories(snap_cli_flags_linux_test PRIVATE host)
  add_test(NAME cli_flags_linux COMMAND snap_cli_flags_linux_test)

  # A command-line flag beats the saved setting, for one run, and is never written back.
  snap_os_test(snap_cli_precedence_linux_test tests/platform/cli_precedence_linux_test.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_include_directories(snap_cli_precedence_linux_test PRIVATE host)
  target_compile_options(snap_cli_precedence_linux_test PRIVATE -w)
  add_test(NAME cli_precedence_linux COMMAND snap_cli_precedence_linux_test)

  # Settings files written by older builds or by upstream v1.5.0 (which retired 61 keys this build keeps) must load without loss.
  snap_os_test(snap_config_compat_linux_test tests/platform/config_compat_linux_test.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_compile_options(snap_config_compat_linux_test PRIVATE -w)
  add_test(NAME config_compat_linux COMMAND snap_config_compat_linux_test)

  snap_os_test(snap_uipace_linux_test tests/mods/uipace_test.cpp)
  target_include_directories(snap_uipace_linux_test PRIVATE host)
  add_test(NAME uipace_linux COMMAND snap_uipace_linux_test)

  # This test checks how bind_all() treats generated stubs, so it gets a fixed table that is in the repository instead of generated/unimplemented.cpp (derived
  # from the user's game binary, so CI only has an empty placeholder). The game and every other target still link the real generated file.
  set(SNAP_HLE_CORE_TEST_SOURCES ${SNAP_LINUX_HLE_CORE_SOURCES})
  list(REMOVE_ITEM SNAP_HLE_CORE_TEST_SOURCES generated/unimplemented.cpp)
  snap_os_test(snap_hle_core_linux_test tests/platform/hle_core_linux_test.cpp tests/platform/hle_core_stub_table.cpp ${SNAP_HLE_CORE_TEST_SOURCES} runtime/hle/zip_read.cpp runtime/mods/mods_core.cpp runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_compile_options(snap_hle_core_linux_test PRIVATE -w)
  add_test(NAME hle_core_linux COMMAND snap_hle_core_linux_test)

  add_executable(snap_audio_dsp_linux_test tests/audio/dsp_test.cpp)
  target_include_directories(snap_audio_dsp_linux_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/runtime/audio)
  target_compile_options(snap_audio_dsp_linux_test PRIVATE -w)
  add_test(NAME audio_dsp_linux COMMAND snap_audio_dsp_linux_test)

  snap_os_test(snap_fs_linux_test tests/platform/fs_linux_test.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_compile_options(snap_fs_linux_test PRIVATE -w)
  add_test(NAME fs_linux COMMAND snap_fs_linux_test)

  snap_os_test(snap_hid_linux_test tests/platform/hid_linux_test.cpp host/mods/ride_mouse_cam.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_compile_options(snap_hid_linux_test PRIVATE -w)
  add_test(NAME hid_linux COMMAND snap_hid_linux_test)

  # Whole-save backups, save import/export, zip profile backups: upstream's test bodies plus the "game holds the save" cases Windows-only there.
  snap_os_test(snap_save_backup_linux_test tests/platform/save_backup_linux_test.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} ${SNAP_LINUX_SAVE_SOURCES} host/linux/crash_linux.cpp runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_include_directories(snap_save_backup_linux_test PRIVATE host)
  target_compile_options(snap_save_backup_linux_test PRIVATE -w)
  add_test(NAME save_backup_linux COMMAND snap_save_backup_linux_test)

  snap_os_test(snap_sdl3_backend_linux_test tests/platform/sdl3_backend_linux_test.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_compile_options(snap_sdl3_backend_linux_test PRIVATE -w)
  add_test(NAME sdl3_backend_linux COMMAND snap_sdl3_backend_linux_test)

  snap_os_test(snap_profiles_linux_test tests/platform/profiles_linux_test.cpp ${SNAP_LINUX_HLE_CORE_SOURCES} runtime/os/perf.cpp runtime/os/linux/os_host_posix.cpp)
  target_compile_options(snap_profiles_linux_test PRIVATE -w)
  add_test(NAME profiles_linux COMMAND snap_profiles_linux_test)

  add_executable(snap_audio_core_linux_test
    tests/audio/audio_core_linux_test.cpp
    runtime/audio/audio_out.cpp
    runtime/audio/audio_null.cpp
    runtime/audio/linux/audio_host_posix.cpp)
  target_include_directories(snap_audio_core_linux_test PRIVATE runtime/audio)
  target_compile_features(snap_audio_core_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_audio_core_linux_test PRIVATE -w)
  target_link_libraries(snap_audio_core_linux_test PRIVATE Threads::Threads)
  add_test(NAME audio_core_linux COMMAND snap_audio_core_linux_test)

  if(SNAP_HAVE_SDL3)
    add_executable(snap_audio_sdl3_linux_test
      tests/audio/audio_sdl3_linux_test.cpp
      runtime/audio/audio_out.cpp
      runtime/audio/audio_null.cpp
      runtime/audio/linux/audio_host_posix.cpp
      runtime/audio/linux/audio_sdl3.cpp)
    target_include_directories(snap_audio_sdl3_linux_test PRIVATE runtime/audio)
    target_compile_features(snap_audio_sdl3_linux_test PRIVATE cxx_std_20)
    target_compile_options(snap_audio_sdl3_linux_test PRIVATE -w)
    target_compile_definitions(snap_audio_sdl3_linux_test PRIVATE HLE_WITH_SDL3)
    target_link_libraries(snap_audio_sdl3_linux_test PRIVATE Threads::Threads SDL3::SDL3)
    add_test(NAME audio_sdl3_linux
      COMMAND ${CMAKE_COMMAND} -E env SDL_AUDIO_DRIVER=dummy $<TARGET_FILE:snap_audio_sdl3_linux_test>)

    snap_os_test(snap_audio_runtime_linux_test
                 tests/audio/audio_runtime_linux_test.cpp
                 host/linux/hooks_mods_stub.cpp host/loader.cpp host/elf_check.cpp host/hooks.cpp
                 host/guest_tls_hooks.cpp host/mods/drpfast.cpp host/mods/photoexport.cpp host/linux/photoexport_posix.cpp
                 runtime/os/abi.cpp ${SNAP_OS_LAYER_SOURCES}
                 ${SNAP_LINUX_HLE_CORE_SOURCES} ${SNAP_LINUX_AUDIO_SOURCES})
    target_include_directories(snap_audio_runtime_linux_test PRIVATE host)
    target_compile_definitions(snap_audio_runtime_linux_test PRIVATE HLE_WITH_SDL3)
    target_compile_options(snap_audio_runtime_linux_test PRIVATE -w)
    target_link_libraries(snap_audio_runtime_linux_test PRIVATE SDL3::SDL3)
    add_test(NAME audio_runtime_linux
      COMMAND ${CMAKE_COMMAND} -E env SDL_AUDIO_DRIVER=dummy $<TARGET_FILE:snap_audio_runtime_linux_test>)
  endif()

  add_executable(snap_nvn_os_host_linux_test
    tests/nvn/nvn_os_host_linux_test.cpp
    runtime/nvn/linux/nvn_os_host_posix.cpp
    runtime/nvn/linux/nvn_optional_stubs.cpp
    runtime/nvn/linux/nvn_upscale_stub.cpp)
  target_include_directories(snap_nvn_os_host_linux_test PRIVATE runtime/nvn runtime)
  target_compile_features(snap_nvn_os_host_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_nvn_os_host_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_nvn_os_host_linux_test PRIVATE Threads::Threads)
  if(SNAP_HAVE_SDL3)
    target_compile_definitions(snap_nvn_os_host_linux_test PRIVATE HLE_WITH_SDL3)
    target_link_libraries(snap_nvn_os_host_linux_test PRIVATE SDL3::SDL3)
  endif()
  find_package(Vulkan QUIET)
  if(Vulkan_FOUND)
    target_compile_definitions(snap_nvn_os_host_linux_test PRIVATE SNAP_HAVE_VULKAN)
    target_link_libraries(snap_nvn_os_host_linux_test PRIVATE Vulkan::Vulkan)
  endif()
  add_test(NAME nvn_os_host_linux COMMAND snap_nvn_os_host_linux_test)

  # Milestone 1 (FSR 3.1 SR Linux): MIT-licensed FidelityFX SDK v1.1.4 subset (fsr3upscaler + Vulkan backend).
  add_library(snap_ffx_fsr3_linux STATIC
    third_party/FidelityFX/sdk/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp
    third_party/FidelityFX/sdk/src/backends/vk/ffx_vk.cpp
    third_party/FidelityFX/sdk/src/shared/ffx_assert.cpp
    third_party/FidelityFX/sdk/src/shared/ffx_breadcrumbs_list.cpp
    third_party/FidelityFX/sdk/src/shared/ffx_message.cpp
    third_party/FidelityFX/sdk/src/shared/ffx_object_management.cpp)
  target_include_directories(snap_ffx_fsr3_linux
    PUBLIC third_party/FidelityFX third_party/FidelityFX/sdk/include third_party/FidelityFX/sdk/src/backends/shared
    PRIVATE third_party/FidelityFX/sdk/src/shared)
  target_compile_features(snap_ffx_fsr3_linux PRIVATE cxx_std_17)
  target_compile_definitions(snap_ffx_fsr3_linux PUBLIC FFX_GCC=1)
  target_compile_options(snap_ffx_fsr3_linux PRIVATE
    -w -march=x86-64-v3 -include ${PROJECT_SOURCE_DIR}/third_party/FidelityFX/ffx_compat.h)
  target_link_libraries(snap_ffx_fsr3_linux PUBLIC Vulkan::Headers)
  if(Vulkan_FOUND)
    target_link_libraries(snap_ffx_fsr3_linux PUBLIC Vulkan::Vulkan)
  endif()

  set(SNAP_LINUX_NVN_RENDERER_SOURCES ${SNAP_LINUX_SOURCES})
  list(FILTER SNAP_LINUX_NVN_RENDERER_SOURCES INCLUDE REGEX "^runtime/(nvn|fx/ocean_fft|os|hle|audio|ui|mods)/")
  # runtime/hle/fs.cpp is classed `windows` in cmake/source_manifest.txt (it has an #ifdef _WIN32 branch), so the selection above leaves it out; this library needs its Linux (#else) branch
  # (hle::register_fs, snap_fs_state_save), as the save sources are listed explicitly where they are used.
  list(APPEND SNAP_LINUX_NVN_RENDERER_SOURCES runtime/hle/fs.cpp)
  add_library(snap_nvn_renderer_linux STATIC
    ${SNAP_LINUX_NVN_RENDERER_SOURCES}
    host/linux/window_opts_linux.cpp)
  target_include_directories(snap_nvn_renderer_linux PRIVATE
    runtime host runtime/nvn runtime/ui runtime/ui/third_party/imgui runtime/hle runtime/fx/ocean_fft)
  target_compile_features(snap_nvn_renderer_linux PRIVATE cxx_std_20)
  target_compile_options(snap_nvn_renderer_linux PRIVATE -w -march=x86-64-v3 -fno-strict-aliasing)
  if(SNAP_RELEASE_BUILD)
    target_compile_definitions(snap_nvn_renderer_linux PRIVATE SNAP_RELEASE_BUILD=1)
    target_compile_options(snap_nvn_renderer_linux PRIVATE -ffile-prefix-map=${PROJECT_SOURCE_DIR}=.)
  elseif(EXISTS "${SNAP_SHADER_HARNESS_DLL}")
    target_compile_definitions(snap_nvn_renderer_linux PRIVATE NVN_HARNESS_DLL="${SNAP_SHADER_HARNESS_DLL}")
  endif()
  target_link_libraries(snap_nvn_renderer_linux PUBLIC snap_ffx_fsr3_linux Vulkan::Headers Threads::Threads ${CMAKE_DL_LIBS})
  if(SNAP_HAVE_SDL3)
    target_compile_definitions(snap_nvn_renderer_linux PUBLIC HLE_WITH_SDL3)
    target_link_libraries(snap_nvn_renderer_linux PUBLIC SDL3::SDL3)
  endif()
  if(Vulkan_FOUND)
    target_link_libraries(snap_nvn_renderer_linux PUBLIC Vulkan::Vulkan)
  endif()
  set_target_properties(snap_nvn_renderer_linux PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)

  add_executable(snap_nvn_renderer_linux_test
    tests/nvn/nvn_renderer_linux_test.cpp)
  target_include_directories(snap_nvn_renderer_linux_test PRIVATE runtime/nvn runtime)
  target_compile_features(snap_nvn_renderer_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_nvn_renderer_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_nvn_renderer_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME nvn_renderer_linux COMMAND snap_nvn_renderer_linux_test)

  add_executable(snap_write_watch_linux_test
    tests/nvn/write_watch_linux_test.cpp)
  target_include_directories(snap_write_watch_linux_test PRIVATE runtime/nvn runtime)
  target_compile_features(snap_write_watch_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_write_watch_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_write_watch_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME write_watch_linux COMMAND snap_write_watch_linux_test)

  add_executable(snap_window_sdl3_linux_test
    tests/nvn/window_sdl3_linux_test.cpp
    host/linux/window_sdl3.cpp)
  target_include_directories(snap_window_sdl3_linux_test PRIVATE ${CMAKE_SOURCE_DIR} runtime/nvn runtime)
  target_compile_features(snap_window_sdl3_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_window_sdl3_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_window_sdl3_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME window_sdl3_linux COMMAND snap_window_sdl3_linux_test)

  # These two run a real Host::Init, which reads and writes the default data and cache folders (settings.cfg, the pipeline/shader cache). Point them at
  # a folder inside the build tree so running the suite never changes a developer's real settings or caches (it used to rewrite
  # ~/.local/share/SnapRecomp/settings.cfg and ~/.cache/SnapRecomp/shadercache). The Vulkan loader still finds the system ICDs.
  set(SNAP_TEST_HOME "${CMAKE_BINARY_DIR}/test_home_nvn")
  set_tests_properties(nvn_renderer_linux window_sdl3_linux PROPERTIES ENVIRONMENT
    "XDG_DATA_HOME=${SNAP_TEST_HOME}/data;XDG_CONFIG_HOME=${SNAP_TEST_HOME}/config;XDG_CACHE_HOME=${SNAP_TEST_HOME}/cache;NVN_CACHE_DIR=${SNAP_TEST_HOME}/cache/nvn")

  add_executable(snap_window_opts_linux_test
    tests/platform/window_opts_linux_test.cpp)
  target_include_directories(snap_window_opts_linux_test PRIVATE ${CMAKE_SOURCE_DIR} host runtime)
  target_compile_features(snap_window_opts_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_window_opts_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_window_opts_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME window_opts_linux COMMAND snap_window_opts_linux_test)

  add_executable(snap_cheats_linux_test
    tests/platform/cheats_linux_test.cpp)
  target_include_directories(snap_cheats_linux_test PRIVATE ${CMAKE_SOURCE_DIR} runtime)
  target_compile_features(snap_cheats_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_cheats_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_cheats_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME cheats_linux COMMAND snap_cheats_linux_test)

  add_executable(snap_ui_overlay_linux_test
    tests/nvn/ui_overlay_linux_test.cpp
    host/linux/window_sdl3.cpp)
  target_include_directories(snap_ui_overlay_linux_test PRIVATE ${CMAKE_SOURCE_DIR} runtime/nvn runtime runtime/ui runtime/ui/third_party/imgui)
  target_compile_features(snap_ui_overlay_linux_test PRIVATE cxx_std_20)
  target_compile_options(snap_ui_overlay_linux_test PRIVATE -Wall -Wextra)
  target_link_libraries(snap_ui_overlay_linux_test PRIVATE snap_nvn_renderer_linux)
  add_test(NAME ui_overlay_linux COMMAND snap_ui_overlay_linux_test)

  set(SNAP_LINUX_PREP_SOURCES
    host/linux/nso2elf_linux.cpp
    host/linux/version_check_linux.cpp
    host/linux/prep_cache_linux.cpp
    host/linux/container_linux.cpp
    host/linux/dump_extract_linux.cpp
    host/linux/prep_controller_linux.cpp)

  if(SNAP_HAVE_SDL3)
    foreach(_t IN ITEMS snap_init_linux_test snap_hle_core_linux_test snap_fs_linux_test snap_hid_linux_test snap_sdl3_backend_linux_test snap_profiles_linux_test)
      target_compile_definitions(${_t} PRIVATE HLE_WITH_SDL3)
      target_link_libraries(${_t} PRIVATE SDL3::SDL3)
    endforeach()
    if(EXISTS "${SNAP_AOT_MAIN_LIB}" AND EXISTS "${SNAP_AOT_SDK_LIB}")
      target_sources(snap_boot_linux PRIVATE
        host/linux/launcher_config_linux.cpp
        host/linux/launcher_gui_linux.cpp
        ${SNAP_LINUX_PREP_SOURCES})
      target_include_directories(snap_boot_linux PRIVATE runtime/ui/third_party/imgui)
      target_compile_definitions(snap_boot_linux PRIVATE HLE_WITH_SDL3 SNAP_HAS_LAUNCHER_GUI=1)
      target_link_libraries(snap_boot_linux PRIVATE SDL3::SDL3)
    endif()

    snap_os_test(snap_launcher_gui_linux_test
                 tests/platform/launcher_gui_linux_test.cpp
                 host/linux/launcher_config_linux.cpp
                 host/linux/launcher_gui_linux.cpp
                 ${SNAP_LINUX_PREP_SOURCES}
                 runtime/util/sha256.cpp
                 runtime/ui/third_party/imgui/imgui.cpp
                 runtime/ui/third_party/imgui/imgui_draw.cpp
                 runtime/ui/third_party/imgui/imgui_tables.cpp
                 runtime/ui/third_party/imgui/imgui_widgets.cpp)
    target_include_directories(snap_launcher_gui_linux_test PRIVATE host runtime/ui/third_party/imgui)
    target_link_libraries(snap_launcher_gui_linux_test PRIVATE SDL3::SDL3)
    add_test(NAME launcher_gui_linux COMMAND snap_launcher_gui_linux_test)
  endif()

  snap_os_test(snap_prep_pipeline_linux_test
               tests/platform/prep_pipeline_linux_test.cpp
               ${SNAP_LINUX_PREP_SOURCES}
               runtime/util/sha256.cpp)
  target_include_directories(snap_prep_pipeline_linux_test PRIVATE host)
  target_compile_options(snap_prep_pipeline_linux_test PRIVATE -Wall -Wextra)
  add_test(NAME prep_pipeline_linux
    COMMAND ${CMAKE_COMMAND} -E env SNAP_REPO_ROOT=${PROJECT_SOURCE_DIR} $<TARGET_FILE:snap_prep_pipeline_linux_test>)

  snap_os_test(snap_launcher_config_linux_test
               tests/platform/launcher_config_linux_test.cpp
               host/linux/launcher_config_linux.cpp)
  target_include_directories(snap_launcher_config_linux_test PRIVATE host)
  add_test(NAME launcher_config_linux COMMAND snap_launcher_config_linux_test)

  set_source_files_properties(
    runtime/hle/profiles.cpp
    runtime/hle/linux/hle_host_posix.cpp
    runtime/hle/linux/input_backend_sdl3.cpp
    tests/platform/hle_core_linux_test.cpp
    tests/platform/fs_linux_test.cpp
    tests/platform/hid_linux_test.cpp
    tests/platform/sdl3_backend_linux_test.cpp
    tests/platform/profiles_linux_test.cpp
    host/linux/init_linux.cpp
    tests/platform/init_linux_test.cpp
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")

  add_test(NAME preflight_linux
    COMMAND ${CMAKE_COMMAND} -E env SNAP_BOOT_LINUX_BIN=$<TARGET_FILE:snap_boot_linux>
            ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/preflight_linux_test.py)

  # RecompLauncher setup step: `snap_boot_linux prepare-inputs` checks and stages the five prebuilt inputs (docs/recomplauncher.md).
  add_test(NAME prepare_inputs_linux
    COMMAND ${CMAKE_COMMAND} -E env SNAP_BOOT_LINUX_BIN=$<TARGET_FILE:snap_boot_linux>
            ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/prepare_inputs_linux_test.py)
  add_test(NAME recomplauncher_linux
    COMMAND ${CMAKE_COMMAND} -E env SNAP_BOOT_LINUX_BIN=$<TARGET_FILE:snap_boot_linux>
            ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/recomplauncher_linux_test.py)
  # Updater: version ordering, SHA256SUMS parser, Ed25519 (RFC 8032 vectors), release selection, curl fetch, install and rollback, with disposable keys.
  snap_os_test(snap_updater_test tests/platform/updater_test.cpp runtime/util/sha256.cpp
               runtime/updater/version.cpp runtime/updater/sums.cpp runtime/updater/verify.cpp runtime/updater/release.cpp
               runtime/updater/fetch.cpp runtime/updater/install.cpp runtime/updater/updater.cpp
               third_party/monocypher/monocypher.c third_party/monocypher/monocypher-ed25519.c)
  add_test(NAME updater COMMAND snap_updater_test)
  add_test(NAME release_workflow
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/release_workflow_test.py)
  add_test(NAME appimage_version
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/appimage_version_test.py)
  add_test(NAME appimage_abi
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/appimage_abi_test.py)
  add_test(NAME source_commit
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/source_commit_test.py)
  add_test(NAME release_source_check
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/release_source_check_test.py)
  add_test(NAME release_assets_check
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/release_assets_check_test.py)
  add_test(NAME release_verify_cli
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/release_verify_cli_test.py)
  add_test(NAME ci_workflow
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/ci_workflow_test.py)
  add_test(NAME ci_ctest_judge
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/ci_ctest_test.py)
  # The release workflow runs this on the signature it just made, with the keys the app embeds, before anything is published.
  snap_os_test(snap_release_verify scripts/release_verify.cpp runtime/updater/verify.cpp runtime/updater/sums.cpp runtime/updater/version.cpp
               third_party/monocypher/monocypher.c third_party/monocypher/monocypher-ed25519.c)
  add_test(NAME updater_e2e
    COMMAND ${CMAKE_COMMAND} -E env SNAP_UPDATER_TEST_BIN=$<TARGET_FILE:snap_updater_test> SNAP_BOOT_LINUX_BIN=$<TARGET_FILE:snap_boot_linux>
            ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/updater_e2e_test.py)
  add_executable(snap_sha256_test tests/platform/sha256_test.cpp runtime/util/sha256.cpp)
  target_compile_features(snap_sha256_test PRIVATE cxx_std_20)
  add_test(NAME sha256 COMMAND snap_sha256_test)

  snap_os_test(snap_crash_linux_test tests/platform/crash_linux_test.cpp host/linux/crash_linux.cpp)
  target_include_directories(snap_crash_linux_test PRIVATE host)
  add_test(NAME crash_linux COMMAND snap_crash_linux_test)

  # Stage 5d-a: Linux AOT static libraries (libsnap_main.a / libsnap_sdk.a).
  # Only defined when generated AOT C sources are present (SNAP_AOT_GEN_DIR); never makes the repo build fail when absent.
  set(SNAP_AOT_GEN_DIR "${PROJECT_SOURCE_DIR}/generated/v262144" CACHE PATH "Directory containing generated main/ and sdk/ AOT C sources")
  set(SNAP_AOT_BUILD_DIR "${CMAKE_BINARY_DIR}/aot" CACHE PATH "Output directory for Linux AOT objects and archives")
  if(EXISTS "${SNAP_AOT_GEN_DIR}/main/manifest.json" AND EXISTS "${SNAP_AOT_GEN_DIR}/sdk/manifest.json")
    set(SNAP_AOT_MAIN_LIB "${SNAP_AOT_BUILD_DIR}/main/lib/libsnap_main.a")
    set(SNAP_AOT_SDK_LIB "${SNAP_AOT_BUILD_DIR}/sdk/lib/libsnap_sdk.a")
    add_custom_target(snap_aot_main
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/recomp/snap_build_linux.py
              --gen ${SNAP_AOT_GEN_DIR}/main --out ${SNAP_AOT_BUILD_DIR}/main --lib snap_main --cc ${CMAKE_C_COMPILER}
      COMMENT "Building Linux AOT archive libsnap_main.a")
    add_custom_target(snap_aot_sdk
      COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/recomp/snap_build_linux.py
              --gen ${SNAP_AOT_GEN_DIR}/sdk --out ${SNAP_AOT_BUILD_DIR}/sdk --lib snap_sdk --cc ${CMAKE_C_COMPILER}
      COMMENT "Building Linux AOT archive libsnap_sdk.a")
  endif()
  add_test(NAME aot_build_linux
    COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/aot_build_linux_test.py)
endif()

# Pure checks, no compiler needed: they run anywhere CMake and Python run.
add_test(NAME source_classification
  COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/recomp/test_source_classification.py)
add_test(NAME os_neutral_interfaces
  COMMAND ${Python3_EXECUTABLE} -I ${PROJECT_SOURCE_DIR}/tests/platform/test_os_neutral.py)
add_test(NAME source_selection
  COMMAND ${CMAKE_COMMAND} -DSNAP_TEST_ROOT=${PROJECT_SOURCE_DIR} -P ${PROJECT_SOURCE_DIR}/cmake/tests/check_selection.cmake)
