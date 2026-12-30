// Gesher: a Gesher window's input method side. See ime.h, docs/input.md
// ("Text input") and ADR 0039.

#include <windows.h>
#include <imm.h>

#include <stdio.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_set>

#include "ime.h"
#include "../hwui/window/input_modifiers.h"
#include "thread_watch.h"
#include "touch_keyboard.h"
#include "text_service.h"

namespace gesher {
namespace input {

namespace {

const wchar_t kProp[] = L"GesherImeWindow";

// Window-thread work posted by the other threads (wParam: an Op).
UINT UpdateMessage() {
  static const UINT message = RegisterWindowMessageW(L"GesherImeUpdate");
  return message;
}
// Sent by ~ImeWindow: restore the procedure (lParam: the Impl).
UINT DetachMessage() {
  static const UINT message = RegisterWindowMessageW(L"GesherImeDetach");
  return message;
}
UINT FilterKeyMessage() {
  static const UINT message = RegisterWindowMessageW(L"GesherImeFilterKey");
  return message;
}

enum Op : int {
  kOpState = 1, kOpCaret = 2, kOpComplete = 3, kOpCancel = 4, kOpShowKeyboard = 5,
  kOpHideKeyboard = 6,
  kOpDocument = 7, kOpPump = 8, kOpTestService = 9, kOpGeometry = 10,
};

LRESULT CALLBACK ImeProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

// The thread's modifiers as TranslateMessage saw them (gesher::WindowEvent's bits).
int32_t KeyModifiers() {
  return ReadModifiers(GetKeyState);
}

std::u16string ReadString(HIMC imc, DWORD index) {
  LONG bytes = ImmGetCompositionStringW(imc, index, nullptr, 0);
  if (bytes <= 0) return {};
  std::wstring buffer(static_cast<size_t>(bytes) / sizeof(wchar_t), L'\0');
  ImmGetCompositionStringW(imc, index, buffer.data(), static_cast<DWORD>(bytes));
  return std::u16string(buffer.begin(), buffer.end());
}

bool IsText(uint32_t ch) { return ch >= 0x20 && ch != 0x7f; }

// Reports (stderr) window-thread work that took long: an IME that keeps the
// window's thread waiting shows up in the app's log.
const char kNewline[] = {10, 0};

struct SlowWatch {
  const char* what;
  int detail;
  // Awake time, as the thread watch: a sleep during the message is no delay.
  uint64_t start = ThreadWatchClockMs();
  ~SlowWatch() {
    uint64_t ms = ThreadWatchClockMs() - start;
    if (ms >= 500) {
      fprintf(stderr, "gesher-ime: %s (%d) took %llu ms on the window's thread%s", what, detail,
              static_cast<unsigned long long>(ms), kNewline);
      fflush(stderr);
    }
  }
};

}  // namespace

struct ImeWindow::Impl {
  // COM calls can dispatch a nested detach while an outer procedure is using
  // this object. The owner and every active procedure each retain one lease.
  std::atomic<int> references{1};
  void Retain() { references.fetch_add(1); }
  void Release() { if (references.fetch_sub(1) == 1) delete this; }
  struct Lease {
    Impl* impl;
    explicit Lease(Impl* value) : impl(value) { impl->Retain(); }
    ~Lease() { impl->Release(); }
  };
  ThreadWatch* retired_watch = nullptr;
  ~Impl() { StopThreadWatch(retired_watch); }
  HWND hwnd = nullptr;
  WNDPROC original = nullptr;
  // The procedure could not be restored (another subclass is on top): pass
  // everything on.
  bool detached = false;
  std::atomic<bool> window_destroyed{false};
  // The watch on the window's thread (thread_watch.h); null when none.
  std::atomic<ThreadWatch*> watch{nullptr};

  // Shared with the other threads.
  std::mutex mutex;
  std::deque<TextEvent> events;
  TextInputState state;
  TextDocument document;
  TextGeometry geometry;
  int32_t caret[4] = {0, 0, 0, 0};
  bool has_caret = false;
  int32_t caret_epoch = -1;

  // The window's thread only.
  std::unordered_set<WPARAM> consumed;  // keys whose WM_KEYDOWN the input method took
  std::unordered_set<WPARAM> tsf_consumed;
  std::deque<uint32_t> own_chars;       // WM_CHARs to come whose keys' KeyEvents type them
  wchar_t high_surrogate = 0;
  bool composing = false;
  bool associated = true;  // the window has the thread's default input context
  bool caret_created = false;
  int32_t caret_size[2] = {0, 0};
  std::shared_ptr<TextService> tsf;
  int32_t tsf_epoch = -1;
  bool updating_tsf = false, deferred_document = false;

  LRESULT CallOriginal(UINT msg, WPARAM wparam, LPARAM lparam) {
    return CallWindowProcW(original, hwnd, msg, wparam, lparam);
  }

  TextInputState State() {
    std::lock_guard<std::mutex> lock(mutex);
    return state;
  }

  void ResetTextService() {
    auto service = std::move(tsf);
    tsf_epoch = -1;
    // A COM notification can replace the editor while the old Update/Focus
    // still holds its lease. Restore the old association now, before attaching
    // the successor, so delayed destruction cannot overwrite its focus owner.
    if (service) service->Retire();
  }

  // Queues `event` and hands the window's procedure its marker.
  void Emit(TextEvent event) {
    if (detached) return;
    {
      std::lock_guard<std::mutex> lock(mutex);
      events.push_back(std::move(event));
    }
    CallOriginal(WM_CHAR, kTextEventMarker, 1);
  }

  void ApplyDocument() {
    if (detached) return;
    if (updating_tsf) { deferred_document = true; return; }
    updating_tsf = true;
    struct UpdateLease {
      Impl* owner;
      ~UpdateLease() {
        owner->updating_tsf = false;
        bool pending = owner->deferred_document;
        owner->deferred_document = false;
        // Never post while an inner COM callback is draining the queue. The
        // next snapshot runs only after retire/attach/update has returned.
        if (pending && !owner->detached)
          PostMessageW(owner->hwnd, UpdateMessage(), kOpDocument, 0);
      }
    } update{this};
    TextInputState s;
    TextDocument snapshot;
    { std::lock_guard<std::mutex> lock(mutex); s = state; snapshot = document; }
    if (!s.active || !s.ime) { ResetTextService(); return; }
    if (snapshot.epoch != s.editor_epoch) return;
    if (tsf && tsf_epoch != snapshot.epoch) ResetTextService();
    if (deferred_document || detached) return;
    if (!snapshot.available) { ResetTextService(); return; }
    if (!tsf) {
      HRESULT result = E_FAIL;
      const char* step = nullptr;
      auto created = TextService::Attach(hwnd, std::move(snapshot), [this](DocumentEdit edit) {
        TextEvent event;
        event.kind = TextEvent::kDocumentReplace + static_cast<int32_t>(edit.kind);
        event.text = std::move(edit.text); event.epoch = edit.epoch;
        event.revision = edit.revision; event.start = edit.start; event.end = edit.end;
        Emit(std::move(event));
      }, [this] { if (!detached) PostMessageW(hwnd, UpdateMessage(), kOpPump, 0); }, &result, &step);
      const TextInputState current = State();
      if (detached || !current.active || !current.ime || current.editor_epoch != s.editor_epoch) return;
      tsf = std::move(created);
      if (!tsf) {
        fprintf(stderr, "gesher-ime: TSF attach failed 0x%08lx at %s%s",
                static_cast<unsigned long>(result), step != nullptr ? step : "an unnamed step", kNewline);
      } else {
        tsf_epoch = s.editor_epoch;
        auto service = tsf;
        service->Focus(GetFocus() == hwnd);
        if (detached) return;
        Apply(kOpCaret);
        Apply(kOpGeometry);
      }
    } else {
      // Update can notify a COM sink which pumps a nested detach. Retain the
      // service/store until the whole notification stack has returned.
      auto service = tsf;
      service->Update(std::move(snapshot));
    }
  }

  void EmitText(std::u16string text) {
    if (text.empty()) return;
    TextEvent e;
    e.kind = TextEvent::kCommit;
    e.text = std::move(text);
    Emit(std::move(e));
  }

  // A UTF-16 unit of text (WM_CHAR, WM_IME_CHAR): surrogate pairs joined,
  // control characters (their keys' KeyEvents do what they do) dropped.
  void Unit(wchar_t c) {
    if (IS_HIGH_SURROGATE(c)) {
      high_surrogate = c;
      return;
    }
    std::u16string text;
    if (IS_LOW_SURROGATE(c)) {
      if (high_surrogate != 0) {
        text.push_back(static_cast<char16_t>(high_surrogate));
        text.push_back(static_cast<char16_t>(c));
      }
    } else if (IsText(c)) {
      text.push_back(static_cast<char16_t>(c));
    }
    high_surrogate = 0;
    EmitText(std::move(text));
  }

  LRESULT KeyDown(UINT msg, WPARAM vk, LPARAM lparam) {
    SlowWatch watch{"WM_KEYDOWN", static_cast<int>(vk)};
    if (vk == VK_PROCESSKEY && associated) {
      // An IME took the key; its key-up may come as either code.
      UINT real = ImmGetVirtualKey(hwnd);
      if (real != 0 && real != VK_PROCESSKEY) consumed.insert(real);
      consumed.insert(VK_PROCESSKEY);
      return 0;
    }
    if (vk == VK_PACKET) {
      // SendInput's Unicode input (KEYEVENTF_UNICODE): its WM_CHAR is the text.
      consumed.insert(VK_PACKET);
      return 0;
    }
    // What TranslateMessage made of the key in the thread's layout and key
    // state, asked again without touching that state (flag 4: no dead key is
    // consumed). Peeking at the queued WM_CHAR would see an earlier key's when
    // keys come in a burst of posted messages.
    const int32_t scan = static_cast<int32_t>((lparam >> 16) & 0x1ff);
    uint32_t ch = 0;
    bool dead = false;
    {
      BYTE keys[256];
      wchar_t out[8];
      if (GetKeyboardState(keys)) {
        int n = ToUnicodeEx(static_cast<UINT>(vk), static_cast<UINT>(scan & 0xff), keys, out, 8,
                            4, GetKeyboardLayout(0));
        if (n < 0) dead = true;
        if (n >= 1) ch = static_cast<uint32_t>(out[0]);
      }
    }
    const int32_t modifiers = KeyModifiers();
    const TextInputState s = State();
    if (s.active) {
      if (s.enter_action != 0 && vk == VK_RETURN && !HasShortcutModifier(modifiers)) {
        consumed.insert(vk);
        if ((lparam & (1 << 30)) == 0) {  // not a repeat
          TextEvent e;
          e.kind = TextEvent::kEditorAction;
          e.cursor = s.enter_action;
          Emit(std::move(e));
        }
        return 0;
      }
      if (dead || (IsText(ch) &&
                   !KeyEventTypes(static_cast<int32_t>(vk), scan, modifiers, ch))) {
        consumed.insert(vk);
        return 0;
      }
    }
    consumed.erase(vk);  // a fresh press: its key-up is the window's
    if (IsText(ch) && KeyEventTypes(static_cast<int32_t>(vk), scan, modifiers, ch)) {
      own_chars.push_back(ch);
      if (own_chars.size() > 32) own_chars.pop_front();
    }
    return CallOriginal(msg, vk, lparam);
  }

  LRESULT Char(WPARAM wparam) {
    const uint32_t ch = static_cast<uint32_t>(wparam);
    // The characters of keys whose KeyEvents type them come in the keys'
    // order; one that never came (a key TranslateMessage did not see) is
    // passed over.
    for (size_t i = 0; i < own_chars.size() && i < 8; i++) {
      if (own_chars[i] == ch) {
        own_chars.erase(own_chars.begin(), own_chars.begin() + static_cast<long>(i) + 1);
        return 0;
      }
    }
    Unit(static_cast<wchar_t>(ch));
    return 0;
  }

  void Composition(LPARAM flags) {
    SlowWatch watch{"WM_IME_COMPOSITION", static_cast<int>(flags)};
    HIMC imc = ImmGetContext(hwnd);
    if (imc == nullptr) return;
    bool any = false;
    if (flags & GCS_RESULTSTR) {
      EmitText(ReadString(imc, GCS_RESULTSTR));
      // Committed: nothing is composed unless a new string comes with it.
      composing = false;
      any = true;
    }
    if (flags & GCS_COMPSTR) {
      TextEvent e;
      e.kind = TextEvent::kCompose;
      e.text = ReadString(imc, GCS_COMPSTR);
      const int32_t length = static_cast<int32_t>(e.text.size());
      e.cursor = length;
      if (flags & GCS_CURSORPOS) {
        LONG pos = ImmGetCompositionStringW(imc, GCS_CURSORPOS, nullptr, 0);
        if (pos >= 0 && pos <= length) e.cursor = static_cast<int32_t>(pos);
      }
      if (flags & GCS_COMPATTR) {
        LONG n = ImmGetCompositionStringW(imc, GCS_COMPATTR, nullptr, 0);
        if (n > 0) {
          std::string attrs(static_cast<size_t>(n), '\0');
          ImmGetCompositionStringW(imc, GCS_COMPATTR, attrs.data(), static_cast<DWORD>(n));
          for (int32_t i = 0; i < n && i < length; i++) {
            if (attrs[i] == ATTR_TARGET_CONVERTED || attrs[i] == ATTR_TARGET_NOTCONVERTED) {
              if (e.target_start < 0) e.target_start = i;
              e.target_end = i + 1;
            }
          }
        }
      }
      composing = !e.text.empty();
      Emit(std::move(e));
      any = true;
    }
    if (!any) {
      // Neither string: the composition was cancelled.
      TextEvent e;
      e.kind = TextEvent::kCompose;
      composing = false;
      Emit(std::move(e));
    }
    ImmReleaseContext(hwnd, imc);
  }

  LRESULT QueryCharPosition(LPARAM lparam) {
    auto* position = reinterpret_cast<IMECHARPOSITION*>(lparam);
    if (position == nullptr || position->dwSize < sizeof(IMECHARPOSITION)) return 0;
    int32_t c[4];
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!has_caret) return 0;
      std::copy(caret, caret + 4, c);
    }
    POINT p = {c[0], c[1]};
    ClientToScreen(hwnd, &p);
    position->pt = p;
    position->cLineHeight = static_cast<UINT>(c[3]);
    RECT client;
    GetClientRect(hwnd, &client);
    MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&client), 2);
    position->rcDocument = client;
    return 1;
  }

  void Apply(int op) {
    SlowWatch watch{"applying the input method's state", op};
    const TextInputState s = State();
    switch (op) {
      case kOpState: {
        ApplyDocument();
        if (detached) return;
        const TextInputState s = State();
        const bool want = s.active && s.ime;
        if (want != associated) {
          if (!want && composing) {
            // The editor is gone (or takes no compositions): the client keeps
            // what was composed (InputMethodManager finishes it); the IME drops it.
            composing = false;
            if (HIMC imc = ImmGetContext(hwnd)) {
              ImmNotifyIME(imc, NI_COMPOSITIONSTR, CPS_CANCEL, 0);
              ImmReleaseContext(hwnd, imc);
            }
          }
          ImmAssociateContextEx(hwnd, nullptr, want ? IACE_DEFAULT : 0);
          associated = want;
        }
        if (!s.active && caret_created) {
          DestroyCaret();
          caret_created = false;
        }
        if (s.active) Apply(kOpCaret);
        ApplyDocument();
        break;
      }
      case kOpCaret: {
        int32_t c[4];
        {
          std::lock_guard<std::mutex> lock(mutex);
          if (!has_caret || caret_epoch != state.editor_epoch) return;
          std::copy(caret, caret + 4, c);
        }
        if (!s.active) return;
        const int32_t w = c[2] > 0 ? c[2] : 1, h = c[3] > 0 ? c[3] : 1;
        if (!caret_created || caret_size[0] != w || caret_size[1] != h) {
          if (caret_created) DestroyCaret();
          caret_created = CreateCaret(hwnd, nullptr, w, h) != 0;  // never shown
          caret_size[0] = w;
          caret_size[1] = h;
        }
        if (caret_created) SetCaretPos(c[0], c[1]);
        if (auto service = tsf) {
          POINT point{c[0], c[1]};
          ClientToScreen(hwnd, &point);
          service->Caret(RECT{point.x, point.y, point.x + w, point.y + h});
        }
        if (HIMC imc = ImmGetContext(hwnd)) {
          COMPOSITIONFORM composition = {};
          composition.dwStyle = CFS_POINT;
          composition.ptCurrentPos = {c[0], c[1]};
          ImmSetCompositionWindow(imc, &composition);
          CANDIDATEFORM candidate = {};
          candidate.dwIndex = 0;
          candidate.dwStyle = CFS_EXCLUDE;
          candidate.ptCurrentPos = {c[0], c[1] + h};
          candidate.rcArea = {c[0], c[1], c[0] + w, c[1] + h};
          ImmSetCandidateWindow(imc, &candidate);
          ImmReleaseContext(hwnd, imc);
        }
        break;
      }
      case kOpComplete:
      case kOpCancel:
        if (associated) {
          if (HIMC imc = ImmGetContext(hwnd)) {
            ImmNotifyIME(imc, NI_COMPOSITIONSTR, op == kOpComplete ? CPS_COMPLETE : CPS_CANCEL,
                         0);
            ImmReleaseContext(hwnd, imc);
          }
        }
        break;
      case kOpDocument: ApplyDocument(); break;
      case kOpGeometry: {
        TextGeometry current;
        { std::lock_guard<std::mutex> lock(mutex); current = geometry; }
        if (auto service = tsf; service && s.active && s.ime
            && s.editor_epoch == tsf_epoch && current.epoch == tsf_epoch)
          service->Geometry(std::move(current));
        break;
      }
      case kOpPump: if (auto service = tsf) service->Pump(); break;
      default:
        break;
    }
  }

  // On the window's thread: 1 when the procedure is the window's own again.
  LRESULT Detach() {
    detached = true;
    ResetTextService();
    if (caret_created) {
      DestroyCaret();
      caret_created = false;
    }
    if (reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC)) == ImeProc) {
      SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original));
      RemovePropW(hwnd, kProp);
      return 1;
    }
    detached = true;
    return 2;
  }

  LRESULT Handle(UINT msg, WPARAM wparam, LPARAM lparam) {
    Lease lease(this);
    if (detached) return CallOriginal(msg, wparam, lparam);
    ThreadWatch* w = watch.load();
    if (ThreadWatchMessage(w, msg)) return 0;
    uint32_t saved = 0;
    ThreadWatchEnter(w, msg, &saved);
    LRESULT result;
    {
      SlowWatch slow{"message", static_cast<int>(msg)};
      result = Dispatch(msg, wparam, lparam);
    }
    ThreadWatchLeave(w, saved);
    return result;
  }

  LRESULT Dispatch(UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
      case WM_SETFOCUS:
      case WM_KILLFOCUS:
        if (auto service = tsf) service->Focus(msg == WM_SETFOCUS);
        break;
      case WM_KEYDOWN:
      case WM_SYSKEYDOWN:
        return KeyDown(msg, wparam, lparam);
      case WM_KEYUP:
      case WM_SYSKEYUP:
        if (consumed.erase(wparam) != 0) return 0;
        break;
      case WM_CHAR:
        return Char(wparam);
      case WM_UNICHAR: {
        if (wparam == UNICODE_NOCHAR) return TRUE;  // WM_UNICHAR is understood
        const uint32_t cp = static_cast<uint32_t>(wparam);
        std::u16string text;
        if (cp >= 0x10000 && cp <= 0x10ffff) {
          text.push_back(static_cast<char16_t>(0xd800 + ((cp - 0x10000) >> 10)));
          text.push_back(static_cast<char16_t>(0xdc00 + ((cp - 0x10000) & 0x3ff)));
        } else if (cp < 0x10000 && IsText(cp) && (cp < 0xd800 || cp > 0xdfff)) {
          text.push_back(static_cast<char16_t>(cp));
        }
        EmitText(std::move(text));
        return FALSE;
      }
      case WM_IME_SETCONTEXT:
        // The editor draws the composition (inline): no composition window.
        if (wparam && State().active) lparam &= ~static_cast<LPARAM>(ISC_SHOWUICOMPOSITIONWINDOW);
        break;
      case WM_IME_STARTCOMPOSITION:
        if (State().active && associated) return 0;
        break;
      case WM_IME_COMPOSITION:
        if (State().active && associated) {
          Composition(lparam);
          return 0;
        }
        break;
      case WM_IME_ENDCOMPOSITION:
        if (State().active && associated) {
          composing = false;
          TextEvent e;
          e.kind = TextEvent::kComposeEnd;
          Emit(std::move(e));
          return 0;
        }
        break;
      case WM_IME_CHAR:
        if (State().active && associated) {
          Unit(static_cast<wchar_t>(wparam));
          return 0;
        }
        break;
      case WM_IME_REQUEST:
        if (wparam == IMR_QUERYCHARPOSITION && State().active) return QueryCharPosition(lparam);
        break;
      case WM_NCDESTROY: {
        // Destroyed while attached: the window's own procedure gets the rest.
        WNDPROC original_proc = original;
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(original_proc));
        RemovePropW(hwnd, kProp);
        detached = true;
        window_destroyed.store(true);
        ResetTextService();
        return CallWindowProcW(original_proc, hwnd, msg, wparam, lparam);
      }
      default:
        if (msg == UpdateMessage()) {
          if (wparam == kOpTestService) {
            auto service = tsf;
            const TextInputState current = State();
            if (!service || !current.active || !current.ime || tsf_epoch != current.editor_epoch) {
              std::lock_guard<std::mutex> lock(mutex);
              fprintf(stderr, "gesher-ime: TSF test unavailable: service %d active %d ime %d state epoch %d service epoch %d document epoch %d available %d length %zu%s",
                  service != nullptr, current.active, current.ime, current.editor_epoch,
                  tsf_epoch, document.epoch, document.available, document.text.size(), kNewline);
              fflush(stderr);
              return static_cast<LRESULT>(E_UNEXPECTED);
            }
            wchar_t path[32768];
            const DWORD length = GetEnvironmentVariableW(L"GESHER_TSF_TEST_SERVICE", path, 32768);
            if (length == 0 || length >= 32768) return static_cast<LRESULT>(E_INVALIDARG);
            return static_cast<LRESULT>(service->RunTestService(path));
          }
          if (wparam == kOpShowKeyboard || wparam == kOpHideKeyboard) {
            const bool show = wparam == kOpShowKeyboard;
            return static_cast<LRESULT>(input::ShowTouchKeyboard(hwnd, show));
          }
          Apply(static_cast<int>(wparam));
          return 0;
        }
        if (msg == DetachMessage() && reinterpret_cast<Impl*>(lparam) == this) return Detach();
        if (msg == FilterKeyMessage()) {
          auto service = tsf;
          auto* key = reinterpret_cast<const MSG*>(lparam);
          if (!key || key->hwnd != hwnd) return 0;
          const bool up = key->message == WM_KEYUP || key->message == WM_SYSKEYUP;
          const bool paired = up && tsf_consumed.erase(key->wParam) != 0;
          const TextInputState current = State();
          const bool eaten = service && current.active && current.ime &&
              current.editor_epoch == tsf_epoch && service->Key(key->message, key->wParam, key->lParam);
          if (!up && eaten) tsf_consumed.insert(key->wParam);
          return eaten || paired;
        }
        break;
    }
    return CallOriginal(msg, wparam, lparam);
  }
};

namespace {

LRESULT CALLBACK ImeProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  auto* impl = static_cast<ImeWindow::Impl*>(GetPropW(hwnd, kProp));
  if (impl == nullptr) return DefWindowProcW(hwnd, msg, wparam, lparam);
  return impl->Handle(msg, wparam, lparam);
}

}  // namespace

std::unique_ptr<ImeWindow> ImeWindow::Attach(void* hwnd_ptr) {
  HWND hwnd = static_cast<HWND>(hwnd_ptr);
  if (hwnd == nullptr || !IsWindow(hwnd)) return nullptr;
  auto* impl = new Impl;
  impl->hwnd = hwnd;
  impl->original = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd, GWLP_WNDPROC));
  if (impl->original == nullptr || !SetPropW(hwnd, kProp, impl)) {
    delete impl;
    return nullptr;
  }
  SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ImeProc));
  std::unique_ptr<ImeWindow> ime(new ImeWindow(hwnd, impl));
  wchar_t title[128] = {0};
  GetWindowTextW(hwnd, title, 128);
  char name[256] = {0};
  WideCharToMultiByte(CP_UTF8, 0, title, -1, name, sizeof(name), nullptr, nullptr);
  impl->watch.store(StartThreadWatch(hwnd, name));
  // No editor yet: no input context.
  ime->Post(kOpState);
  return ime;
}

ImeWindow::~ImeWindow() {
  HWND hwnd = static_cast<HWND>(hwnd_);
  ThreadWatch* watch = impl_->watch.exchange(nullptr);
  // Keep its state alive for any outer procedure that captured it before a
  // nested COM callback detached the window. Its worker can stop immediately.
  impl_->retired_watch = watch;
  RetireThreadWatch(watch);
  // WM_NCDESTROY has already removed this procedure/property, or there is no
  // window left to call it. Active procedure leases still protect any outer
  // callback; release the connection's owner reference even after HWND reuse.
  if (impl_->window_destroyed.load() || !IsWindow(hwnd)) {
    impl_->Release();
    return;
  }
  DWORD_PTR result = 0;
  if (SendMessageTimeoutW(hwnd, DetachMessage(), 0, reinterpret_cast<LPARAM>(impl_),
                          SMTO_NORMAL | SMTO_ABORTIFHUNG, 5000, &result) != 0 &&
      result == 1) {
    impl_->Release();
  }
  // Otherwise the Impl stays: the window's thread may still call into it.
}

void ImeWindow::Post(int op) {
  PostMessageW(static_cast<HWND>(hwnd_), UpdateMessage(), static_cast<WPARAM>(op), 0);
}

bool ImeWindow::TakeTextEvent(TextEvent* out) {
  std::lock_guard<std::mutex> lock(impl_->mutex);
  if (impl_->events.empty()) return false;
  *out = std::move(impl_->events.front());
  impl_->events.pop_front();
  return true;
}

void ImeWindow::SetTextInput(const TextInputState& state) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // Publication happens outside Java's editor lock. A delayed finish or
    // applyEditor must not disable/replace a newer focused editor.
    if (state.editor_epoch < impl_->state.editor_epoch) return;
    if (state.editor_epoch != impl_->state.editor_epoch || !state.active) {
      impl_->has_caret = false;
      impl_->caret_epoch = -1;
    }
    impl_->state = state;
    if (impl_->document.epoch != state.editor_epoch || !state.active || !state.ime) {
      impl_->document = TextDocument{};
      impl_->document.epoch = state.editor_epoch;
      impl_->geometry = TextGeometry{};
      impl_->geometry.epoch = state.editor_epoch;
    }
  }
  Post(kOpState);
}

void ImeWindow::SetDocument(TextDocument document) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (document.epoch != impl_->state.editor_epoch) return;
    if (!impl_->state.active || !impl_->state.ime) {
      document = TextDocument{};
      document.epoch = impl_->state.editor_epoch;
    }
    impl_->document = std::move(document);
  }
  Post(kOpDocument);
}

void ImeWindow::SetGeometry(TextGeometry geometry) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->state.active || !impl_->state.ime || geometry.epoch != impl_->state.editor_epoch) return;
    impl_->geometry = std::move(geometry);
  }
  Post(kOpGeometry);
}

std::weak_ptr<TextService> ImeWindow::TextServiceForTest() {
  return impl_->tsf;
}

int32_t ImeWindow::RunTextServiceTest() {
  DWORD_PTR result = 0;
  if (!SendMessageTimeoutW(static_cast<HWND>(hwnd_), UpdateMessage(), kOpTestService, 0,
                           SMTO_NORMAL | SMTO_ABORTIFHUNG, 10000, &result)) {
    return static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
  }
  return static_cast<int32_t>(result);
}

void ImeWindow::SetCaret(int32_t x, int32_t y, int32_t width, int32_t height, int32_t epoch) {
  {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->state.active || epoch != impl_->state.editor_epoch) return;
    impl_->caret[0] = x;
    impl_->caret[1] = y;
    impl_->caret[2] = width;
    impl_->caret[3] = height;
    impl_->has_caret = true;
    impl_->caret_epoch = epoch;
  }
  Post(kOpCaret);
}

int32_t ImeWindow::ShowTouchKeyboard(bool show) {
  DWORD_PTR result = 0;
  if (!SendMessageTimeoutW(static_cast<HWND>(hwnd_), UpdateMessage(),
                           show ? kOpShowKeyboard : kOpHideKeyboard, 0, SMTO_NORMAL, 5000,
                           &result)) {
    return static_cast<int32_t>(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
  }
  return static_cast<int32_t>(static_cast<LRESULT>(result));
}

void ImeWindow::CompleteComposition(bool cancel) {
  Post(cancel ? kOpCancel : kOpComplete);
}

}  // namespace input
}  // namespace gesher
