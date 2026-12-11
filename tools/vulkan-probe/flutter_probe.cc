#include "flutter_probe.h"
#include "impeller_vulkan_bridge.h"

#include <dlfcn.h>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <queue>
#include <thread>

namespace {
struct Host {
  explicit Host(flutter::ImpellerVulkanBridge& bridge) : bridge(bridge) {}
  flutter::ImpellerVulkanBridge& bridge;
  void* library = nullptr;
  FlutterEngineProcTable api{};
  FlutterEngine engine = nullptr;
  FlutterEngineAOTData aot = nullptr;
  std::thread::id platform = std::this_thread::get_id();
  struct Scheduled {
    uint64_t time;
    uint64_t sequence;
    FlutterTask task;
    bool operator<(const Scheduled& other) const {
      return time != other.time ? time > other.time : sequence > other.sequence;
    }
  };
  std::mutex tasks_mutex;
  std::priority_queue<Scheduled> tasks;
  uint64_t sequence = 0;
  ~Host() {
    if (engine) api.Shutdown(engine);
    if (aot) api.CollectAOTData(aot);
    if (library) dlclose(library);
  }
  bool Start(const std::string& engine_path, const std::string& bundle) {
    library = dlopen(engine_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) { std::cerr << dlerror() << '\n'; return false; }
    auto get_procs = reinterpret_cast<decltype(&FlutterEngineGetProcAddresses)>(
        dlsym(library, "FlutterEngineGetProcAddresses"));
    api.struct_size = sizeof(api);
    if (!get_procs || get_procs(&api) != kSuccess || !api.RunsAOTCompiledDartCode()) {
      std::cerr << "Cannot load release Flutter embedder API\n"; return false;
    }
    const auto root = std::filesystem::absolute(bundle);
    const auto elf = (root / "lib/libapp.so").string();
    const auto assets = (root / "data/flutter_assets").string();
    const auto icu = (root / "data/icudtl.dat").string();
    FlutterEngineAOTDataSource source{};
    source.type = kFlutterEngineAOTDataSourceTypeElfPath;
    source.elf_path = elf.c_str();
    if (api.CreateAOTData(&source, &aot) != kSuccess) {
      std::cerr << "Cannot load AOT fixture: " << elf << '\n'; return false;
    }
    FlutterTaskRunnerDescription runner{};
    runner.struct_size = sizeof(runner);
    runner.user_data = this;
    runner.identifier = 1;
    runner.runs_task_on_current_thread_callback = [](void* data) {
      return std::this_thread::get_id() == static_cast<Host*>(data)->platform;
    };
    runner.post_task_callback = [](FlutterTask task, uint64_t time, void* data) {
      auto& host = *static_cast<Host*>(data);
      std::lock_guard<std::mutex> lock(host.tasks_mutex);
      host.tasks.push({time, host.sequence++, task});
    };
    FlutterCustomTaskRunners runners{};
    runners.struct_size = sizeof(runners);
    runners.platform_task_runner = &runner;
    const char* switches[] = {"elinux-vulkan-probe", "--enable-impeller"};
    FlutterProjectArgs args{};
    args.struct_size = sizeof(args);
    args.assets_path = assets.c_str();
    args.icu_data_path = icu.c_str();
    args.aot_data = aot;
    args.command_line_argc = 2;
    args.command_line_argv = switches;
    args.custom_task_runners = &runners;
    args.log_message_callback = [](const char* tag, const char* message, void*) {
      std::cout << tag << ": " << message << '\n';
    };
    auto config = bridge.RendererConfig();
    config.vulkan.get_next_image_callback = [](void* data, const FlutterFrameInfo* frame) {
      return static_cast<Host*>(data)->bridge.Acquire(*frame);
    };
    config.vulkan.present_image_callback = [](void* data, const FlutterVulkanImage* image) {
      return static_cast<Host*>(data)->bridge.Present(*image);
    };
    const auto result = api.Run(FLUTTER_ENGINE_VERSION, &config, &args, this, &engine);
    if (result != kSuccess || !engine) {
      std::cerr << "FlutterEngineRun failed: " << result << '\n'; return false;
    }
    FlutterWindowMetricsEvent metrics{};
    metrics.struct_size = sizeof(metrics);
    metrics.width = bridge.extent().width;
    metrics.height = bridge.extent().height;
    metrics.pixel_ratio = 1.0;
    return api.SendWindowMetricsEvent(engine, &metrics) == kSuccess;
  }
  bool PumpTasks() {
    for (;;) {
      FlutterTask task{};
      {
        std::lock_guard<std::mutex> lock(tasks_mutex);
        if (tasks.empty() || tasks.top().time > api.GetCurrentTime()) return true;
        task = tasks.top().task;
        tasks.pop();
      }
      if (api.RunTask(engine, &task) != kSuccess) return false;
    }
  }
};
}  // namespace

int RunFlutterProbe(flutter::ContextVulkan& context, uint32_t width, uint32_t height,
                    unsigned frames, const std::string& engine, const std::string& bundle,
                    const std::function<bool()>& pump) {
  flutter::ImpellerVulkanBridge bridge(context);
  if (!bridge.Initialize(width, height)) {
    std::cerr << "Cannot initialize Impeller WSI bridge\n"; return 1;
  }
  bool complete = false;
  {
    Host host(bridge);
    if (!host.Start(engine, bundle)) return 1;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    unsigned previous = 0;
    while (!bridge.failed() && bridge.presented() < frames && pump() && host.PumpTasks()) {
      const auto count = bridge.presented();
      if (count != previous) {
        previous = count;
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        std::cerr << "Timed out waiting for a Flutter frame\n"; break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    complete = !bridge.failed() && bridge.presented() >= frames;
  }  // Engine shutdown must precede destruction of swapchain and device.
  std::cout << "Flutter Vulkan frames presented: " << bridge.presented() << '\n';
  if (!complete || bridge.failed()) return 1;
  std::cout << "Flutter Vulkan presentation probe: PASS\n";
  return 0;
}
