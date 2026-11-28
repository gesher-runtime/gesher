// gesher: the Windows vsync source and refresh rate (display_timing.h).
//
// QueryDisplayConfig and EnumDisplaySettingsW need GDI declarations. Enable them
// only in this translation unit, before the first Windows include.
#undef NOGDI
#include <windows.h>
#include <dxgi.h>
#include <gesher/builtin_library.h>
#include <jni.h>
#include <nativehelper/jni_macros.h>
#include <time.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cwchar>
#include <mutex>
#include <thread>
#include <vector>

#include "display_timing.h"

namespace gesher::bionic {
namespace {

constexpr int64_t kDefaultPeriod = 16666667;  // documented: Windows reported no rate
constexpr int64_t kModeRefresh = 250000000;   // re-read the monitor and mode every 250 ms

int64_t Now() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return static_cast<int64_t>(t.tv_sec) * 1000000000LL + t.tv_nsec;
}

struct WindowSearch {
  DWORD process;
  HWND first;
};

bool IsOurWindow(HWND window, DWORD process) {
  DWORD owner = 0;
  if (window == nullptr) return false;
  GetWindowThreadProcessId(window, &owner);
  if (owner != process || !IsWindowVisible(window)) return false;
  wchar_t name[32];
  return GetClassNameW(window, name, 32) > 0 && std::wcscmp(name, L"GesherWindow") == 0;
}

BOOL CALLBACK FindWindowOfProcess(HWND window, LPARAM parameter) {
  auto* search = reinterpret_cast<WindowSearch*>(parameter);
  if (!IsOurWindow(window, search->process)) return TRUE;
  search->first = window;
  return FALSE;
}

// The monitor showing this process's window: its foreground window first, then
// any visible one; otherwise the primary monitor.
HMONITOR WindowMonitor() {
  const DWORD process = GetCurrentProcessId();
  HWND window = GetForegroundWindow();
  if (!IsOurWindow(window, process)) {
    WindowSearch search{process, nullptr};
    EnumWindows(FindWindowOfProcess, reinterpret_cast<LPARAM>(&search));
    window = search.first;
  }
  if (window != nullptr) return MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
  const POINT origin{0, 0};
  return MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}

// The refresh period Windows reports for the monitor: QueryDisplayConfig's exact
// rational rate (59.94 Hz stays 59.94), else EnumDisplaySettings' integer rate.
int64_t MonitorPeriod(HMONITOR monitor, RefreshSource* source) {
  *source = RefreshSource::kDefault;
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (monitor == nullptr || !GetMonitorInfoW(monitor, &info)) return kDefaultPeriod;
  UINT32 paths = 0, modes = 0;
  if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &paths, &modes) == ERROR_SUCCESS && paths > 0) {
    std::vector<DISPLAYCONFIG_PATH_INFO> path(paths);
    std::vector<DISPLAYCONFIG_MODE_INFO> mode(modes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &paths, path.data(), &modes, mode.data(), nullptr) ==
        ERROR_SUCCESS) {
      for (UINT32 i = 0; i < paths; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
        name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        name.header.size = sizeof(name);
        name.header.adapterId = path[i].sourceInfo.adapterId;
        name.header.id = path[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(name.viewGdiDeviceName, info.szDevice) != 0) continue;
        const auto& rate = path[i].targetInfo.refreshRate;
        const int64_t period = PeriodFromRate(rate.Numerator, rate.Denominator);
        if (period > 0) {
          *source = RefreshSource::kDisplayConfig;
          return period;
        }
      }
    }
  }
  DEVMODEW settings{};
  settings.dmSize = sizeof(settings);
  if (EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &settings) &&
      settings.dmDisplayFrequency > 1) {
    *source = RefreshSource::kDisplaySettings;
    return PeriodFromRate(settings.dmDisplayFrequency, 1);
  }
  return kDefaultPeriod;
}

using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);

// The DXGI output of a monitor, for its vertical blank.
IDXGIOutput* OutputFor(HMONITOR monitor) {
  static HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  static auto create = dxgi ? reinterpret_cast<CreateFactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory1"))
                            : nullptr;
  if (create == nullptr || monitor == nullptr) return nullptr;
  IDXGIFactory1* factory = nullptr;
  if (FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return nullptr;
  IDXGIOutput* found = nullptr;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT a = 0; found == nullptr && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
    IDXGIOutput* output = nullptr;
    for (UINT o = 0; found == nullptr && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
      DXGI_OUTPUT_DESC desc{};
      if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop && desc.Monitor == monitor) {
        found = output;
      } else {
        output->Release();
      }
    }
    adapter->Release();
  }
  factory->Release();
  return found;
}

// Sleeps until a CLOCK_MONOTONIC time with a high-resolution waitable timer
// (the default timer granularity is far coarser than a refresh period).
void SleepUntil(int64_t deadline) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
  thread_local HANDLE timer =
      CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  for (;;) {
    const int64_t remaining = deadline - Now();
    if (remaining <= 0) return;
    if (timer != nullptr) {
      LARGE_INTEGER due;
      due.QuadPart = -std::max<int64_t>(1, remaining / 100);  // relative, 100 ns units
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(timer, INFINITE);
        continue;
      }
    }
    std::this_thread::sleep_for(std::chrono::nanoseconds(remaining));
  }
}

class WindowsVsyncSource final : public VsyncSource {
 public:
  void RequestVsync(VsyncReceiver* receiver) override {
    std::lock_guard<std::mutex> l(lock_);
    if (std::find(waiting_.begin(), waiting_.end(), receiver) == waiting_.end()) waiting_.push_back(receiver);
    StartLocked();
    cv_.notify_all();
  }

  void WatchRefreshPeriod(VsyncReceiver* receiver, bool watch) override {
    std::lock_guard<std::mutex> l(lock_);
    auto it = std::find(watchers_.begin(), watchers_.end(), receiver);
    if (watch && it == watchers_.end()) watchers_.push_back(receiver);
    if (!watch && it != watchers_.end()) watchers_.erase(it);
    StartLocked();
    cv_.notify_all();
  }

  void Forget(VsyncReceiver* receiver) override {
    std::lock_guard<std::mutex> l(lock_);
    waiting_.erase(std::remove(waiting_.begin(), waiting_.end(), receiver), waiting_.end());
    watchers_.erase(std::remove(watchers_.begin(), watchers_.end(), receiver), watchers_.end());
  }

  int64_t CurrentPeriod() override {
    std::lock_guard<std::mutex> l(mode_lock_);
    const int64_t now = Now();
    if (period_ == 0 || now - mode_at_ >= kModeRefresh) ReadModeLocked(now);
    return period_;
  }

 private:
  void StartLocked() {
    if (started_) return;
    started_ = true;
    std::thread([this] { Loop(); }).detach();  // process lifetime, as the receivers
  }

  // Re-reads the monitor and its period. Returns true when the period changed.
  bool ReadModeLocked(int64_t now) {
    mode_at_ = now;
    HMONITOR monitor = WindowMonitor();
    RefreshSource source;
    const int64_t period = MonitorPeriod(monitor, &source);
    const bool changed = period_ != 0 && period != period_;
    if (monitor != monitor_) {
      monitor_ = monitor;
      monitor_changed_ = true;
    }
    period_ = period;
    return changed;
  }

  // Waits for the next vertical blank of the selected monitor's output, or for
  // the next time on the reported period when there is none to wait for.
  int64_t WaitVblank(int64_t period, bool monitor_changed) {
    if (monitor_changed && output_ != nullptr) {
      output_->Release();
      output_ = nullptr;
    }
    const int64_t now = Now();
    if (output_ == nullptr && now >= retry_output_at_) {
      HMONITOR monitor;
      {
        std::lock_guard<std::mutex> l(mode_lock_);
        monitor = monitor_;
      }
      output_ = OutputFor(monitor);
      cadence_.Reset();
      if (output_ == nullptr) retry_output_at_ = now + 1000000000LL;
    }
    if (output_ != nullptr) {
      if (SUCCEEDED(output_->WaitForVBlank())) {
        const int64_t time = Now();
        if (cadence_.Accept(last_, time, period)) {
          vblank_ = true;
          return time;
        }
        if (cadence_.Exhausted()) {
          // The output's wait does not follow its refresh: pace by the timer.
          output_->Release();
          output_ = nullptr;
          retry_output_at_ = time + 5000000000LL;
        }
      } else {
        output_->Release();
        output_ = nullptr;
        retry_output_at_ = Now() + 1000000000LL;
      }
    }
    const int64_t next = NextOnGrid(last_, period, Now());
    SleepUntil(next);
    vblank_ = false;
    return next;
  }

  void Loop() {
    for (;;) {
      bool frames;
      {
        std::unique_lock<std::mutex> l(lock_);
        // Paused while nothing is requested: no vertical blanks are waited for.
        while (waiting_.empty() && watchers_.empty()) cv_.wait(l);
        frames = !waiting_.empty();
        if (!frames) cv_.wait_for(l, std::chrono::nanoseconds(kModeRefresh));
      }
      int64_t period;
      bool changed, monitor_changed;
      {
        std::lock_guard<std::mutex> l(mode_lock_);
        const int64_t now = Now();
        changed = (period_ == 0 || now - mode_at_ >= kModeRefresh) && ReadModeLocked(now);
        period = period_;
        monitor_changed = monitor_changed_;
        monitor_changed_ = false;
      }
      if (changed) {
        std::vector<VsyncReceiver*> watchers;
        {
          std::lock_guard<std::mutex> l(lock_);
          watchers = watchers_;
        }
        for (VsyncReceiver* r : watchers) r->OnRefreshPeriod(period);
      }
      if (!frames) continue;
      const int64_t time = WaitVblank(period, monitor_changed);
      last_ = time;
      static const bool trace = GetEnvironmentVariableW(L"GESHER_TRACE_DISPLAY", nullptr, 0) > 0;
      if (trace && (vblank_ ? 1 : 0) != traced_) {
        traced_ = vblank_ ? 1 : 0;
        std::fprintf(stderr, "gesher display timing: vsync from %s, period %lld ns\n",
                     vblank_ ? "the monitor's vertical blank (DXGI output)"
                             : "a timer on the reported period (no vertical blank to wait for)",
                     static_cast<long long>(period));
      }
      std::vector<VsyncReceiver*> due;
      {
        std::lock_guard<std::mutex> l(lock_);
        due.swap(waiting_);
      }
      const VsyncEvent event{time, ++id_, period, vblank_};
      for (VsyncReceiver* r : due) r->OnVsync(event);
    }
  }

  std::mutex lock_;
  std::condition_variable cv_;
  std::vector<VsyncReceiver*> waiting_;
  std::vector<VsyncReceiver*> watchers_;
  bool started_ = false;

  std::mutex mode_lock_;
  HMONITOR monitor_ = nullptr;
  bool monitor_changed_ = false;
  int64_t period_ = 0;
  int64_t mode_at_ = 0;

  // Vsync thread only.
  IDXGIOutput* output_ = nullptr;
  int64_t retry_output_at_ = 0;
  VblankCadence cadence_;
  int64_t last_ = 0;
  bool vblank_ = false;
  int traced_ = -1;
  int64_t id_ = 0;
};

}  // namespace

VsyncSource& VsyncSource::Get() {
  static auto* source = new WindowsVsyncSource;  // process lifetime
  return *source;
}

namespace {

// com.gesher.app.DeviceProfile's display refresh rate: the same monitor and
// period as the choreographer's (libgesher_display.so, a built-in library).
jlong RefreshPeriod(JNIEnv*, jclass) { return static_cast<jlong>(VsyncSource::Get().CurrentPeriod()); }

const JNINativeMethod kDisplayMethods[] = {
    {"nativeRefreshPeriod", "()J", NATIVEHELPER_SYSV_JNI_ENTRY(RefreshPeriod)},
};

jint OnLoad(JavaVM* vm, void*) {
  JNIEnv* env = nullptr;
  if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
  jclass c = env->FindClass("com/gesher/app/DeviceProfile");
  if (c == nullptr) return JNI_ERR;
  int result = env->RegisterNatives(c, kDisplayMethods, sizeof(kDisplayMethods) / sizeof(kDisplayMethods[0]));
  env->DeleteLocalRef(c);
  return result == JNI_OK ? JNI_VERSION_1_6 : JNI_ERR;
}

const gesher_builtin_symbol kDisplaySymbols[] = {{"JNI_OnLoad", reinterpret_cast<void*>(&OnLoad)}};
[[maybe_unused]] const bool g_display_library = [] {
  gesher_register_builtin_library("libgesher_display.so", kDisplaySymbols, 1);
  return true;
}();

}  // namespace
}  // namespace gesher::bionic
