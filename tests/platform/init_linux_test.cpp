// SPDX-License-Identifier: MIT
// Stage 5D-B2: tests init_guest_runtime() controlled initialization sequence,
// TLS hook binding, TLR+0x1f0 setup, preflight failure handling, no-op mod stubs,
// and confirms run_initializers() / nnMain() are NOT executed.
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "linux/crash_linux.h"

#include "hle/guest_tls.h"
#include "linux/init_linux.h"
#include "audio/audio_out.h"
#include "loader.h"
#include "os/os.h"

extern "C" {
extern const uint64_t main_fn_addrs[1] = {0};
extern const GuestFn main_fn_ptrs[1] = {nullptr};
extern const uint64_t main_fn_count = 0;
extern const char *const main_import_names[1] = {""};
extern const uint64_t main_import_stub_addrs[1] = {0};
extern const uint64_t main_import_count = 0;
extern const uint64_t sdk_fn_addrs[1] = {0};
extern const GuestFn sdk_fn_ptrs[1] = {nullptr};
extern const uint64_t sdk_fn_count = 0;

void rt_mod_entry(Cpu *);
void rt_gm_arena7_size(Cpu *);
void rt_gm_ui_enter(Cpu *);
void rt_ui_opt_event(Cpu *);
}

static std::atomic<int> g_fail{0}, g_checks{0};
#define CHECK(cond) do { g_checks++; if (!(cond)) { std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); g_fail++; } } while (0)

#include "synthetic_elf.h"

int main() {
    // 1. No-op mod hooks must preserve Cpu state untouched.
    {
        Cpu c{};
        c.x[0] = 0x1234;
        c.x[10] = 0x3800000;
        rt_mod_entry(&c);
        rt_gm_arena7_size(&c);
        rt_gm_ui_enter(&c);
        rt_ui_opt_event(&c);
        CHECK(c.x[0] == 0x1234);
        CHECK(c.x[10] == 0x3800000);
    }

    // 2. Missing ELFs fail cleanly at Preflight without calling loader::load().
    {
        snap_linux::BootOpts bad;
        bad.main_elf = "/nonexistent/main.elf";
        bad.sdk_elf = "/nonexistent/sdk.elf";
        bad.cmd = "init";
        snap_linux::InitResult res;
        CHECK(!snap_linux::init_guest_runtime(bad, false, res));
        CHECK(!res.ok);
        CHECK(res.stage == snap_linux::InitStage::Preflight);
        CHECK(os_current_cpu() == nullptr);
    }

    // 3. Controlled initialization sequence with synthetic AArch64 ELFs (stops before run_initializers/nnMain).
    char dir_tmpl[] = "/tmp/snap_init_test_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    CHECK(dir != nullptr);
    if (dir) {
        struct EnvGuard {
            std::string name;
            bool had = false;
            std::string old;
            explicit EnvGuard(const char *n) : name(n) {
                if (const char *v = std::getenv(n)) { had = true; old = v; }
            }
            ~EnvGuard() {
                if (had) setenv(name.c_str(), old.c_str(), 1);
                else unsetenv(name.c_str());
            }
        };
        EnvGuard g_home("HOME"), g_xcfg("XDG_CONFIG_HOME"), g_xdata("XDG_DATA_HOME");
        EnvGuard g_hcfg("SNAP_HLE_CONFIG"), g_romfs("SNAP_ROMFS"), g_sdir("SNAP_SAVE_DIR"), g_sroot("SNAP_SAVE_ROOT");

        const std::string base(dir);
        setenv("HOME", (base + "/home").c_str(), 1);
        setenv("XDG_CONFIG_HOME", (base + "/xdg_cfg").c_str(), 1);
        setenv("XDG_DATA_HOME", (base + "/xdg_data").c_str(), 1);
        setenv("SNAP_HLE_CONFIG", (base + "/hle.json").c_str(), 1);
        setenv("SNAP_ROMFS", (base + "/romfs").c_str(), 1);
        setenv("SNAP_SAVE_DIR", (base + "/save").c_str(), 1);
        setenv("SNAP_SAVE_ROOT", (base + "/save").c_str(), 1);

        const std::string main_p = base + "/main.elf";
        const std::string sdk_p = base + "/sdk.elf";
        const bool elfs_written = write_test_elf(main_p, false) && write_test_elf(sdk_p, true);
        CHECK(elfs_written);
        if (!elfs_written) {
            // Everything below needs these files. Without them (usually a full or read-only /tmp) the run used to continue into a crash.
            std::fprintf(stderr, "init_linux_test: cannot write the synthetic ELFs under %s (is the filesystem full or read-only?); aborting this test\n", dir);
            std::error_code rm_ec;
            std::filesystem::remove_all(base, rm_ec);
            std::printf("init_linux_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
            return 1;
        }

        snap_linux::BootOpts opts;
        opts.main_elf = main_p;
        opts.sdk_elf = sdk_p;
        opts.cmd = "init";
        snap_linux::InitResult res;
        CHECK(snap_linux::init_guest_runtime(opts, false, res));
        CHECK(res.ok);
        CHECK(res.stage == snap_linux::InitStage::ReadyBeforeInitializers);
        CHECK(res.tls_hooks_bound == 2);
        CHECK(res.hle_overrides_bound > 100);
        CHECK(res.audio_overrides_bound == 16);
        {
            int audio_n = 0;
            const SnapAudioOverride *audio_tab = snap_audio_overrides(&audio_n);
            CHECK(audio_tab != nullptr && audio_n == 16);
            for (int i = 0; i < audio_n; ++i) {
                CHECK(loader::find_override(audio_tab[i].mangled) != nullptr);
            }
        }
        CHECK(res.nvn_bound);
        CHECK(res.nvn_procs_bound > 50);
        CHECK(res.codec_stubs_bound == 2);
        CHECK(res.hooks_installed);
        CHECK(loader::find_override("nvnBootstrapLoader") != nullptr);
        CHECK(loader::find_override("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE") != nullptr);
        CHECK(loader::find_override("_ZN2nn5codec19HardwareOpusDecoderC1Ei") != nullptr);
        CHECK(loader::find_override("_ZN2nn3ngc15ProfanityFilterC1Ev") != nullptr);
        if (res.window_created) {
            CHECK(res.native_window != nullptr);
            CHECK(snap_linux::host_window() != nullptr);
            const auto ev = snap_linux::pump_host_window_events();
            CHECK(!ev.quit_requested);
        }
        CHECK(loader::find_override("_ZN2nn2oe16GetOperationModeEv") != nullptr);
        CHECK(loader::find_override("_ZN2nn2fs8MountRomEPKcPvm") != nullptr);
        CHECK(loader::find_override("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj") != nullptr);
        CHECK(res.main_cpu != nullptr);
        CHECK(res.main_thread_type != 0);
        CHECK(res.tpidr != 0);
        CHECK(res.tlr_tp_word == res.tpidr);
        CHECK(res.initializers_run == 0);
        CHECK(loader::g_init_log.empty());
        CHECK(os_current_cpu() == res.main_cpu);
        CHECK(os_current_thread_type() == res.main_thread_type);

        // Stage 6E-D: verify run pipeline preparation & mock execution ordering without calling real guest code.
        {
            snap_linux::InitResult bad_init;
            snap_linux::RunPlan bad_plan;
            std::string err;
            CHECK(!snap_linux::prepare_run_pipeline(opts, bad_init, bad_plan, err));
            CHECK(!err.empty());

            snap_linux::RunPlan plan;
            CHECK(snap_linux::prepare_run_pipeline(opts, res, plan, err));
            CHECK(plan.valid);
            CHECK(plan.main_cpu == res.main_cpu);
            // Provide synthetic non-zero addresses to test ordering through mock GuestExecutionOps.
            plan.startup_addr = 0x7100001000ull;
            plan.nnmain_addr = 0x7100002000ull;

            static std::vector<std::string> s_calls;
            s_calls.clear();
            snap_linux::GuestExecutionOps mock_ops{
                [](Cpu *c, bool log) -> int {
                    (void)c; (void)log;
                    s_calls.emplace_back("run_initializers");
                    return 42;
                },
                [](Cpu *c, uint64_t addr) {
                    (void)c;
                    s_calls.emplace_back(addr == 0x7100001000ull ? "call_guest:startup" : "call_guest:nnMain");
                },
                []() {
                    s_calls.emplace_back("stop_vi_vsync");
                },
            };

            snap_linux::RunResult run_res;
            CHECK(snap_linux::execute_run_pipeline(plan, mock_ops, run_res, err));
            CHECK(run_res.ok);
            CHECK(run_res.initializers_run == 42);
            CHECK(run_res.called_startup && run_res.called_nnmain && run_res.stopped_vsync);
            CHECK(s_calls.size() == 4);
            CHECK(s_calls[0] == "run_initializers" && s_calls[1] == "call_guest:startup" &&
                  s_calls[2] == "call_guest:nnMain" && s_calls[3] == "stop_vi_vsync");

            // Also verify --stop-after-init stops before nninitStartup / nnMain.
            s_calls.clear();
            plan.stop_after_init = true;
            CHECK(snap_linux::execute_run_pipeline(plan, mock_ops, run_res, err));
            CHECK(run_res.ok && run_res.stopped_after_init && !run_res.called_startup && !run_res.called_nnmain);
            CHECK(s_calls.size() == 2 && s_calls[0] == "run_initializers" && s_calls[1] == "stop_vi_vsync");

            // Missing GuestExecutionOps must fail cleanly.
            snap_linux::GuestExecutionOps empty_ops{};
            CHECK(!snap_linux::execute_run_pipeline(plan, empty_ops, run_res, err));
            CHECK(loader::g_init_log.empty());
        }

        snap_linux::shutdown_guest_runtime();
        CHECK(snap_linux::host_window() == nullptr);

        // Verify present loop shutdown checks respect both window-close and async SIGTERM.
        {
            snap_linux::clear_shutdown_request();
            int exit_code = -1;
            CHECK(!snap_linux::check_present_exit(false, &exit_code));
            CHECK(snap_linux::check_present_exit(true, &exit_code) && exit_code == 0);

            CHECK(snap_linux::install_signal_handlers(false));
            std::raise(SIGTERM);
            CHECK(snap_linux::shutdown_requested());
            CHECK(snap_linux::shutdown_signal() == SIGTERM);
            CHECK(snap_linux::check_present_exit(false, &exit_code));
            CHECK(exit_code == 128 + SIGTERM);
            snap_linux::clear_shutdown_request();
            snap_linux::uninstall_signal_handlers();
        }

        std::error_code ec;
        std::filesystem::remove_all(base, ec);
    }

    std::printf("init_linux_test: %d checks, %d failures\n", g_checks.load(), g_fail.load());
    return g_fail.load() ? 1 : 0;
}
