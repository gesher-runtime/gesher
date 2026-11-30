// input_probe's Precision Touchpad checks (docs/input.md, #778): a real
// Windows DirectManipulation viewport attached to a real HWND by
// compat/hwui/window/touchpad_pinch.cc, driven through the status and content
// calls its event handler makes (no touchpad is needed). Its own translation
// unit: windows.h, apart from AOSP's headers.
#undef NOGDI
#undef WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>

#include <memory>
#include <thread>
#include <vector>

#include "touchpad_pinch.h"

using gesher::TouchpadPinch;

namespace {

struct Scroll {
  float nx, ny;
};

TouchpadPinch* g_pinch = nullptr;

LRESULT CALLBACK ProbeProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_TIMER && wparam == TouchpadPinch::kTimerId && g_pinch != nullptr) {
    g_pinch->OnTimer();
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void Pump(int ms) {
  const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(ms);
  MSG msg;
  do {
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    Sleep(5);
  } while (GetTickCount64() < end);
}

bool Centered(TouchpadPinch* pinch) {
  float m[6] = {};
  const float c = -static_cast<float>(TouchpadPinch::kContentMargin);
  return pinch->ContentTransform(m) && m[0] == 1.0f && m[3] == 1.0f && m[4] == c && m[5] == c;
}

void Run(void (*check)(bool, const char*)) {
  if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) {
    check(false, "touchpad: COM STA for DirectManipulation");
    return;
  }
  WNDCLASSW wc = {};
  wc.lpfnWndProc = ProbeProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"GesherTouchpadProbe";
  RegisterClassW(&wc);
  HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"touchpad probe", WS_OVERLAPPEDWINDOW, 0, 0,
                              640, 480, nullptr, nullptr, wc.hInstance, nullptr);
  std::vector<Scroll> scrolls;
  std::vector<TouchpadPinch::Phase> phases;
  std::unique_ptr<TouchpadPinch> pinch;
  if (hwnd != nullptr) {
    pinch = TouchpadPinch::Attach(
        hwnd,
        [&phases](TouchpadPinch::Phase phase, float, float, float) { phases.push_back(phase); },
        [&scrolls](float, float, float nx, float ny) { scrolls.push_back({nx, ny}); }, 64.0f);
  }
  check(pinch != nullptr,
        "touchpad: DirectManipulation viewport with translation X/Y, rails, inertia and scaling "
        "attaches to a real HWND");
  if (pinch == nullptr) {
    if (hwnd != nullptr) DestroyWindow(hwnd);
    CoUninitialize();
    return;
  }
  g_pinch = pinch.get();
  const float M = static_cast<float>(TouchpadPinch::kContentMargin);
  pinch->OnTimer();
  check(Centered(pinch.get()), "touchpad: the viewport starts at its content's center, scale 1");

  // Recentering runs a manipulation of its own (RUNNING, READY): without a
  // touchpad contact it is no gesture and scrolls nothing.
  pinch->OnViewportStatus(TouchpadPinch::Status::kRunning);
  const bool started_without_contact = pinch->gesture_running();
  pinch->OnViewportStatus(TouchpadPinch::Status::kReady);
  pinch->ResetViewportTransform();
  pinch->OnTimer();
  Pump(50);
  check(!started_without_contact && scrolls.empty() && phases.empty(),
        "touchpad: a manipulation without a touchpad contact (a recentering) scrolls nothing");

  // A two-finger pan: content up 704 px and left 32 px, then inertia, READY.
  pinch->OnTouchpadContact();
  pinch->OnViewportStatus(TouchpadPinch::Status::kRunning);
  for (int k = 1; k <= 10; ++k) pinch->OnContent(1.0f, -M, -M - 64.0f * static_cast<float>(k));
  pinch->OnViewportStatus(TouchpadPinch::Status::kInertia);
  pinch->OnContent(1.0f, -M - 32.0f, -M - 704.0f);
  float nx = 0, ny = 0;
  for (const Scroll& s : scrolls) {
    nx += s.nx;
    ny += s.ny;
  }
  check(pinch->gesture_running() && scrolls.size() == 11 && ny > -11.001f && ny < -10.999f &&
            nx > 0.499f && nx < 0.501f && phases.empty(),
        "touchpad: a pan from the real viewport's start, inertia included, is wheel notches "
        "(704 px up: 11 toward the user; 32 px left: 0.5 to the right), no pinch");
  const size_t pan_scrolls = scrolls.size();
  pinch->OnViewportStatus(TouchpadPinch::Status::kReady);
  for (int i = 0; i < 5; ++i) {
    pinch->OnTimer();
    Pump(16);
  }
  check(!pinch->gesture_running() && Centered(pinch.get()) && scrolls.size() == pan_scrolls,
        "touchpad: READY ends the pan and recenters the real viewport without a scroll");

  // A pinch: scale changes are pinch steps, their translation no scroll.
  pinch->OnTouchpadContact();
  pinch->OnViewportStatus(TouchpadPinch::Status::kRunning);
  pinch->OnContent(1.5f, -M * 1.5f + 20.0f, -M * 1.5f);
  pinch->OnContent(2.0f, -M * 2.0f + 37.0f, -M * 2.0f - 11.0f);
  pinch->OnViewportStatus(TouchpadPinch::Status::kReady);
  for (int i = 0; i < 5; ++i) {
    pinch->OnTimer();
    Pump(16);
  }
  check(phases.size() == 4 && phases[0] == TouchpadPinch::Phase::kBegin &&
            phases[1] == TouchpadPinch::Phase::kUpdate &&
            phases[2] == TouchpadPinch::Phase::kUpdate &&
            phases[3] == TouchpadPinch::Phase::kEnd && scrolls.size() == pan_scrolls &&
            Centered(pinch.get()),
        "touchpad: a zoom is pinch begin, updates, end with no scroll; READY resets the zoom");

  // Focus loss mid-pinch: Cancel(false) leaves the end to the translator's
  // ACTION_CANCEL; WM_CANCELMODE's Cancel() ends it.
  phases.clear();
  pinch->OnTouchpadContact();
  pinch->OnViewportStatus(TouchpadPinch::Status::kRunning);
  pinch->OnContent(1.25f, -M, -M);
  pinch->Cancel(/*emit_end=*/false);
  const bool silent_cancel = phases.size() == 2 && !pinch->gesture_running();
  pinch->OnTouchpadContact();
  pinch->OnViewportStatus(TouchpadPinch::Status::kRunning);
  pinch->OnContent(1.25f, -M, -M);
  pinch->Cancel();
  pinch->OnTimer();
  Pump(50);
  check(silent_cancel && phases.size() == 5 && phases[4] == TouchpadPinch::Phase::kEnd &&
            Centered(pinch.get()) && scrolls.size() == pan_scrolls,
        "touchpad: Cancel stops a pinch (with or without kEnd) and recenters the viewport");

  g_pinch = nullptr;
  pinch.reset();
  DestroyWindow(hwnd);
  UnregisterClassW(wc.lpszClassName, wc.hInstance);
  CoUninitialize();
}

}  // namespace

// On a thread of its own: a COM STA with the window's message loop.
void ProbeTouchpadDirectManipulation(void (*check)(bool, const char*)) {
  std::thread(Run, check).join();
}
