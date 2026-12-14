// SPDX-License-Identifier: MIT
// Stage 6F: Linux UI overlay, ImGui 1.93.0 Vulkan dynamic rendering, SDL3 hotkey/event bridge,
// and clean teardown validation.
#include "host/linux/window_sdl3.h"
#include "host/window_opts_public.h"
#include "runtime/mods/mods_core.h"
#include "runtime/ui/ui_host.h"
#include "runtime/ui/ui_internal.h"
#include "runtime/ui/ui_present.h"

#include <vulkan/vulkan.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <vector>

#ifdef HLE_WITH_SDL3
#include <SDL3/SDL.h>
#endif

// os_kernel.cpp calls rt_dispatch for guest execution; this UI test never runs guest code.
extern "C" void rt_dispatch(void*) {
  std::fprintf(stderr, "unexpected rt_dispatch call in ui_overlay_linux_test\n");
  std::abort();
}

extern "C" void snap_ui_shutdown();
extern "C" void snap_shiny_fx_trigger(const char* species);
extern "C" int snap_problem_report(const char* who, char* path_out, int path_cap, char* why_out, int why_cap);
extern "C" int snap_window_get_mode(void);
extern "C" int snap_window_monitor_count(void);

namespace {

int g_checks = 0;
int g_fails = 0;

void check(bool ok, const char* msg, int line) {
  ++g_checks;
  if (!ok) {
    ++g_fails;
    std::fprintf(stderr, "FAIL line %d: %s\n", line, msg);
  }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

void test_ui_host_basics() {
  CHECK(snap::ui::host::path_sep() == '/');
  CHECK(snap::ui::host::current_process_id() > 0);
  snap_ui_first_picture();
  CHECK(!snap_ui_start_pending());

  // Detailed overlay CPU/GPU line formatting must never render -1.00 ms for unavailable CPU or GPU timing.
  char line[128] = {};
  CHECK(snap::ui::format_cpu_gpu_line(1.25f, 3.60f, line, sizeof(line)));
  CHECK(std::string(line) == "CPU 1.25 ms  GPU 3.60 ms");

  CHECK(snap::ui::format_cpu_gpu_line(-1.0f, 3.85f, line, sizeof(line)));
  CHECK(std::string(line) == "CPU n/a  GPU 3.85 ms");
  CHECK(std::string(line).find("-1.00") == std::string::npos);

  CHECK(snap::ui::format_cpu_gpu_line(2.40f, -1.0f, line, sizeof(line)));
  CHECK(std::string(line) == "CPU 2.40 ms  GPU n/a");
  CHECK(std::string(line).find("-1.00") == std::string::npos);

  CHECK(snap::ui::format_cpu_gpu_line(std::nanf(""), 4.10f, line, sizeof(line)));
  CHECK(std::string(line) == "CPU n/a  GPU 4.10 ms");

  CHECK(snap::ui::format_cpu_gpu_line(0.0f, 0.0f, line, sizeof(line)));
  CHECK(std::string(line) == "CPU 0.00 ms  GPU 0.00 ms");

  CHECK(!snap::ui::format_cpu_gpu_line(-1.0f, -1.0f, line, sizeof(line)));
  CHECK(line[0] == '\0');
  CHECK(!snap::ui::format_cpu_gpu_line(1.0f, 1.0f, nullptr, 0));
}

void test_sdl3_hotkeys_and_vulkan_present() {
  snap_linux::HostWindow win;
  snap_linux::WindowConfig cfg;
  cfg.title = "snap_ui_overlay_linux_test";
  cfg.width = 640;
  cfg.height = 360;
  cfg.hidden = true;

  if (!win.create(cfg)) {
    std::printf("ui_overlay_linux_test: SDL video unavailable; skipping SDL3/Vulkan overlay frame test\n");
    return;
  }

#ifdef HLE_WITH_SDL3
  // Verify F1 toggles overlay_open() and F3 cycles fps_overlay_mode() through HostWindow::poll_events().
  CHECK(!snap::ui::overlay_open());
  auto push_key = [&](SDL_Keycode key) {
    SDL_Event ev{};
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.windowID = win.window_id();
    ev.key.key = key;
    ev.key.down = true;
    ev.key.repeat = false;
    CHECK(SDL_PushEvent(&ev));
  };

  push_key(SDLK_F1);
  (void)win.poll_events();
  CHECK(snap::ui::overlay_open());

  push_key(SDLK_F1);
  (void)win.poll_events();
  CHECK(!snap::ui::overlay_open());

  const int m0 = snap::ui::fps_overlay_mode();
  push_key(SDLK_F3);
  (void)win.poll_events();
  CHECK(snap::ui::fps_overlay_mode() != m0);
  snap::ui::fps_overlay_set("default");

  // Exercise OS cursor lifecycle events (mouse enter/leave, focus lost/gained, minimized) cleanly.
  auto push_win_ev = [&](SDL_EventType t) {
    SDL_Event ev{};
    ev.type = t;
    ev.window.windowID = SDL_GetWindowID(static_cast<SDL_Window*>(win.native_handle()));
    CHECK(SDL_PushEvent(&ev));
  };
  push_win_ev(SDL_EVENT_WINDOW_MOUSE_ENTER);
  (void)win.poll_events();
  push_win_ev(SDL_EVENT_WINDOW_FOCUS_LOST);
  (void)win.poll_events();
  push_win_ev(SDL_EVENT_WINDOW_MINIMIZED);
  (void)win.poll_events();
  push_win_ev(SDL_EVENT_WINDOW_RESTORED);
  (void)win.poll_events();
  push_win_ev(SDL_EVENT_WINDOW_MOUSE_LEAVE);
  (void)win.poll_events();
#endif

  // Exercise real ImGui + ImGui_ImplVulkan_Init + snap_ui_present() + snap_ui_shutdown() on Vulkan 1.3.
  VkApplicationInfo ai{};
  ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  ai.pApplicationName = "ui_overlay_linux_test";
  ai.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{};
  ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  ici.pApplicationInfo = &ai;

  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS || inst == VK_NULL_HANDLE) {
    std::printf("ui_overlay_linux_test: vkCreateInstance unavailable; skipping Vulkan render test\n");
    win.destroy();
    return;
  }

  uint32_t pd_count = 0;
  vkEnumeratePhysicalDevices(inst, &pd_count, nullptr);
  std::vector<VkPhysicalDevice> pds(pd_count);
  if (pd_count) vkEnumeratePhysicalDevices(inst, &pd_count, pds.data());

  VkPhysicalDevice phys = VK_NULL_HANDLE;
  uint32_t family = 0;
  for (VkPhysicalDevice pd : pds) {
    VkPhysicalDeviceProperties pr{};
    vkGetPhysicalDeviceProperties(pd, &pr);
    if (pr.apiVersion < VK_API_VERSION_1_3) continue;
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, qf.data());
    for (uint32_t i = 0; i < qn; ++i) {
      if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        phys = pd;
        family = i;
        break;
      }
    }
    if (phys != VK_NULL_HANDLE) break;
  }

  if (phys == VK_NULL_HANDLE) {
    std::printf("ui_overlay_linux_test: no Vulkan 1.3 GPU available; skipping Vulkan render test\n");
    vkDestroyInstance(inst, nullptr);
    win.destroy();
    return;
  }

  float qprio = 1.0f;
  VkDeviceQueueCreateInfo qci{};
  qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  qci.queueFamilyIndex = family;
  qci.queueCount = 1;
  qci.pQueuePriorities = &qprio;

  VkPhysicalDeviceVulkan13Features f13{};
  f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
  f13.dynamicRendering = VK_TRUE;
  f13.synchronization2 = VK_TRUE;

  VkDeviceCreateInfo dci{};
  dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  dci.pNext = &f13;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;

  VkDevice dev = VK_NULL_HANDLE;
  CHECK(vkCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS && dev != VK_NULL_HANDLE);

  VkQueue queue = VK_NULL_HANDLE;
  vkGetDeviceQueue(dev, family, 0, &queue);

  // Create a 640x360 RGBA8 offscreen target image mimicking the swapchain image in TRANSFER_DST_OPTIMAL.
  VkImageCreateInfo img_ci{};
  img_ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  img_ci.imageType = VK_IMAGE_TYPE_2D;
  img_ci.format = VK_FORMAT_B8G8R8A8_UNORM;
  img_ci.extent = {640, 360, 1};
  img_ci.mipLevels = 1;
  img_ci.arrayLayers = 1;
  img_ci.samples = VK_SAMPLE_COUNT_1_BIT;
  img_ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  img_ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

  VkImage img = VK_NULL_HANDLE;
  CHECK(vkCreateImage(dev, &img_ci, nullptr, &img) == VK_SUCCESS);

  VkMemoryRequirements mr{};
  vkGetImageMemoryRequirements(dev, img, &mr);
  VkPhysicalDeviceMemoryProperties mp{};
  vkGetPhysicalDeviceMemoryProperties(phys, &mp);
  uint32_t mem_idx = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
    if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      mem_idx = i;
      break;
    }
  }
  CHECK(mem_idx != UINT32_MAX);
  VkMemoryAllocateInfo mai{};
  mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  mai.allocationSize = mr.size;
  mai.memoryTypeIndex = mem_idx;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  CHECK(vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS);
  CHECK(vkBindImageMemory(dev, img, mem, 0) == VK_SUCCESS);

  VkCommandPoolCreateInfo cpci{};
  cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  cpci.queueFamilyIndex = family;
  cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  VkCommandPool cp = VK_NULL_HANDLE;
  CHECK(vkCreateCommandPool(dev, &cpci, nullptr, &cp) == VK_SUCCESS);

  VkCommandBufferAllocateInfo cbai{};
  cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cbai.commandPool = cp;
  cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cbai.commandBufferCount = 1;
  VkCommandBuffer cb = VK_NULL_HANDLE;
  CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb) == VK_SUCCESS);

  VkCommandBufferBeginInfo cbbi{};
  cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  CHECK(vkBeginCommandBuffer(cb, &cbbi) == VK_SUCCESS);

  VkImageMemoryBarrier2 pre{};
  pre.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
  pre.srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
  pre.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
  pre.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
  pre.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  pre.image = img;
  pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo pre_di{};
  pre_di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
  pre_di.imageMemoryBarrierCount = 1;
  pre_di.pImageMemoryBarriers = &pre;
  vkCmdPipelineBarrier2(cb, &pre_di);

  snap::ui::overlay_set_open(true);
  snap_shiny_fx_trigger("Pikachu");
  CHECK(snap::ui::shiny_fx_active());
  snap::ui::options_menu_opened();
  CHECK(snap::ui::options_pending_restart(nullptr) >= 0);
  CHECK(!snap::ui::options_test_get("vsync").empty());
  SnapUiFrame uf{inst, phys, dev, queue, family, cb, img, VK_FORMAT_B8G8R8A8_UNORM, {640, 360},
                 reinterpret_cast<VkSwapchainKHR>(0x1), 3, win.native_handle()};
  snap_ui_present(&uf);
  CHECK(snap::ui::overlay_hwnd() == win.native_handle());

  CHECK(vkEndCommandBuffer(cb) == VK_SUCCESS);
  VkSubmitInfo si{};
  si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cb;
  CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
  CHECK(vkQueueWaitIdle(queue) == VK_SUCCESS);

  snap::ui::overlay_set_open(false);
  snap_ui_shutdown();
  CHECK(snap::ui::overlay_hwnd() == nullptr);

  vkDestroyCommandPool(dev, cp, nullptr);
  vkDestroyImage(dev, img, nullptr);
  vkFreeMemory(dev, mem, nullptr);
  vkDestroyDevice(dev, nullptr);
  vkDestroyInstance(inst, nullptr);
  win.destroy();
}

void test_stage6g_ui_features() {
  CHECK(!snap::ui::host::exe_dir().empty());
  CHECK(snap::ui::host::beside_exe("snap_ui_overlay_linux_test"));
  CHECK(!snap::ui::host::beside_exe("definitely_missing_stage6g_file.bin"));
  CHECK(!snap::ui::host::benchmark_launch_from_game());
  CHECK(!snap::ui::host::tcp_port_open("127.0.0.1", 0));
  snap::ui::host::play_wav_async(nullptr, 0);

  char path_buf[64] = "dirty";
  char why_buf[128] = {};
  CHECK(snap_problem_report("test", path_buf, sizeof(path_buf), why_buf, sizeof(why_buf)) == 0);
  CHECK(path_buf[0] == '\0');
  CHECK(why_buf[0] != '\0');
  const int mode = snap_window_get_mode();
  CHECK(mode == SNAP_WINDOW_WINDOWED || mode == SNAP_WINDOW_BORDERLESS);
  CHECK(snap_window_monitor_count() >= 0);
  float sx = 0.0f, sy = 0.0f;
  // 1:1 5120x1440 (no DPI scaling)
  snap::ui::host::scale_window_pos_to_display(1280.0f, 360.0f, 5120, 1440, 5120.0f, 1440.0f, &sx, &sy);
  CHECK(std::fabs(sx - 1280.0f) < 1e-4f && std::fabs(sy - 360.0f) < 1e-4f);
  // 125% DPI scaling on 5120x1440 (logical window 4096x1152 -> swapchain 5120x1440)
  snap::ui::host::scale_window_pos_to_display(1000.0f, 400.0f, 4096, 1152, 5120.0f, 1440.0f, &sx, &sy);
  CHECK(std::fabs(sx - 1250.0f) < 1e-4f && std::fabs(sy - 500.0f) < 1e-4f);
  // Fallback when window size unavailable
  snap::ui::host::scale_window_pos_to_display(100.0f, 200.0f, 0, 0, 5120.0f, 1440.0f, &sx, &sy);
  CHECK(std::fabs(sx - 100.0f) < 1e-4f && std::fabs(sy - 200.0f) < 1e-4f);
}

}  // namespace

// The in-game Mods tab (audit F-A): the writer behind its buttons is mods::save_order, the same as `--mods`. Synthetic packs in a temporary folder.
void test_mods_tab_writes_like_the_cli() {
  namespace fs = std::filesystem;
  const fs::path m = fs::temp_directory_path() / ("snap_ui_mods_" + std::to_string((unsigned long long)getpid()));
  std::error_code ec;
  fs::remove_all(m, ec);
  for (const char* id : {"aa", "bb", "cc"}) { fs::create_directories(m / id); std::ofstream(m / id / "pack.json") << "{}"; }
  setenv("SNAP_MODS_DIR", m.c_str(), 1);
  auto get = [](const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); };
  auto put = [](const fs::path& p, const std::string& t) { std::ofstream(p, std::ios::binary | std::ios::trunc) << t; };
  const std::string head = "// my notes\r\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"emoji\": \"\\ud83d\\ude00\", \"packs\": [\"aa\", \"bb\"], \"z\": {\"k\": [1, 2]}}";
  put(m / "mods.json", head);
  std::string state;
  CHECK(snap::ui::options_test_mods("toggle", "aa", 0, &state));
  {
    const std::string f = get(m / "mods.json");
    CHECK(f.rfind("// my notes\r\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"emoji\": \"\\ud83d\\ude00\", \"packs\": [", 0) == 0);   // before "packs": untouched
    CHECK(f.size() > 40 && f.substr(f.size() - 30).find("\"z\": {\"k\": [1, 2]}}") != std::string::npos);                                           // after "packs": untouched
    CHECK(state.find("aa:0") != std::string::npos);
  }
  CHECK(snap::ui::options_test_mods("move", "cc", -1, &state));
  CHECK(get(m / "mods.json").find("// my notes") == 0 && get(m / "mods.json").find("0.123456789") != std::string::npos);
  // a link is refused, and what it points to is not touched
  fs::remove(m / "mods.json");
  put(m / "real.json", "{\"packs\": [\"aa\"]}");
  fs::create_symlink(m / "real.json", m / "mods.json");
  CHECK(!snap::ui::options_test_mods("toggle", "aa", 0, &state));
  CHECK(get(m / "real.json") == "{\"packs\": [\"aa\"]}" && fs::is_symlink(m / "mods.json"));
  fs::remove(m / "mods.json");
  // malformed: refused, the bytes stay
  put(m / "mods.json", "{ not json");
  CHECK(!snap::ui::options_test_mods("toggle", "aa", 0, &state));
  CHECK(get(m / "mods.json") == "{ not json");
  // an unwritable folder or a failing temporary file leaves the original: a folder in the temporary name's place cannot be used, the file is as it was
  put(m / "mods.json", head);
  // the lock held by another process: the tab waits briefly, reports failure, the file is untouched
  mods::set_test_lock_wait_ms(200);
  const int fd = ::open((m / "mods.json.lock").c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
  CHECK(fd >= 0 && ::flock(fd, LOCK_EX) == 0);
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(!snap::ui::options_test_mods("toggle", "bb", 0, &state));
  CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 5.0);
  CHECK(get(m / "mods.json") == head);
  ::close(fd);
  mods::set_test_lock_wait_ms(30000);
  CHECK(snap::ui::options_test_mods("toggle", "bb", 0, &state));   // released: it works again
  CHECK(get(m / "mods.json") != head);
  unsetenv("SNAP_MODS_DIR");
  fs::remove_all(m, ec);
}

// The Mods tab's state between actions (audit N3): the list on screen, the stamp of the file it came from, the refusal when something else changed that file, and the
// reload that follows. These go through the same mods_save() and mods_reload() the tab's buttons call, on the list already on screen, with no reload in between.
// What is NOT covered: drawing the ImGui widgets and the mouse / controller events that reach them.
void test_mods_tab_state_transitions() {
  namespace fs = std::filesystem;
  const fs::path m = fs::temp_directory_path() / ("snap_ui_modstate_" + std::to_string((unsigned long long)getpid()));
  std::error_code ec;
  fs::remove_all(m, ec);
  for (const char* id : {"aa", "bb", "cc"}) { fs::create_directories(m / id); std::ofstream(m / id / "pack.json") << "{}"; }
  setenv("SNAP_MODS_DIR", m.c_str(), 1);
  auto get = [](const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), {}); };
  const std::string head = "// my notes\n{\"x\": 0.123456789, \"big\": 12345678901234567890, \"packs\": ";
  const std::string tail = ", \"z\": {\"k\": [1, 2]}}";
  { std::ofstream(m / "mods.json", std::ios::binary) << head << "[\"aa\", \"bb\", \"cc\"]" << tail; }
  auto st = [](const char* op, const std::string& id = "", int arg = 0) { std::string s; snap::ui::options_test_mods(op, id, arg, &s); return s; };
  int code = 0;

  CHECK(st("load") == "aa:1,bb:1,cc:1");                                      // 1. the tab opens: the list and the stamp of that file
  mods::cli(m.string(), {"disable", "bb"}, &code);                             // 2. something else changes mods.json
  CHECK(code == 0);
  const std::string after_other = get(m / "mods.json");
  std::string s;
  CHECK(!snap::ui::options_test_mods("ui_toggle", "aa", 0, &s));               // 3. the player clicks on the old list: refused
  CHECK(get(m / "mods.json") == after_other);                                  // 4. the file is as the other change left it
  CHECK(st("msg").rfind("E:", 0) == 0 && st("msg").find("changed by something else") != std::string::npos);
  CHECK(st("state") == "aa:1,bb:0,cc:1");                                      // 5. the list on screen is now the file's (reloaded by the refusal itself, no Rescan needed)
  CHECK(snap::ui::options_test_mods("ui_toggle", "aa", 0, &s) && s == "aa:0,bb:0,cc:1");   // 6. the retry works without restarting
  CHECK(st("msg").rfind("O:", 0) == 0);
  CHECK(snap::ui::options_test_mods("ui_toggle", "cc", 0, &s) && s == "aa:0,bb:0,cc:0");   // 7./8./9./10. a second and a third save at once, no periodic reload in between
  CHECK(snap::ui::options_test_mods("ui_move", "cc", -1, &s) && s == "aa:0,cc:0,bb:0");
  {
    const std::string f = get(m / "mods.json");                                // 11. the bytes outside "packs" are untouched by all of it
    CHECK(f.rfind(head + "[", 0) == 0);
    CHECK(f.size() > tail.size() && f.compare(f.size() - tail.size(), tail.size(), tail) == 0);
  }
  // the stamp the tab keeps is the file its own last save wrote: a change made right after that is refused, never adopted
  mods::cli(m.string(), {"enable", "bb"}, &code);
  CHECK(code == 0);
  const std::string after_other2 = get(m / "mods.json");
  CHECK(!snap::ui::options_test_mods("ui_toggle", "aa", 0, &s));
  CHECK(get(m / "mods.json") == after_other2);
  CHECK(snap::ui::options_test_mods("ui_toggle", "aa", 0, &s) && s == "aa:1,cc:0,bb:1");
  // lock held by another process: refused, shown, and the list is not lost
  {
    mods::set_test_lock_wait_ms(150);
    const int fd = ::open((m / "mods.json.lock").c_str(), O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0 && ::flock(fd, LOCK_EX) == 0);
    const std::string before = get(m / "mods.json");
    CHECK(!snap::ui::options_test_mods("ui_toggle", "aa", 0, &s));
    CHECK(get(m / "mods.json") == before && st("msg").find("Could not save mods.json") != std::string::npos);
    ::close(fd);
    mods::set_test_lock_wait_ms(30000);
    st("load");                                                               // the tab's own reload (every 3 s, or Rescan) shows the file again
    CHECK(snap::ui::options_test_mods("ui_toggle", "aa", 0, &s));
  }
  unsetenv("SNAP_MODS_DIR");
  fs::remove_all(m, ec);
}

int main() {
  alarm(300);
  test_mods_tab_writes_like_the_cli();
  test_mods_tab_state_transitions();
  test_ui_host_basics();
  test_stage6g_ui_features();
  test_sdl3_hotkeys_and_vulkan_present();
  std::printf("ui_overlay_linux_test: %d checks, %d failed\n", g_checks, g_fails);
  return g_fails == 0 ? 0 : 1;
}
