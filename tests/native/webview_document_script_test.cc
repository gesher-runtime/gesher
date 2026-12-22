// Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0
//
// Opt-in regression test for Host::Impl's SetDocumentScript vs Navigate /
// NavigateToString / Reload ordering, without creating a WebView2 runtime:
//   cmake ... -DGESHER_WEBVIEW_BRIDGE_TESTS=ON
//   cmake --build <build-dir> --target webview_document_script_test
//   <build-dir>/webview_document_script_test.exe
//
// Includes compat/webview/webview_host.cc directly to exercise the actual
// production dispatch, completion, cancellation and readiness helpers against an
// in-process fake ICoreWebView2 on the real Windows STA. No renderer is created.
// Also checks ProcessFailed's log detail (ProcessFailedDetail) against fake
// event args and environments at each SDK interface level.
#include "../../compat/webview/webview_host.cc"

#include <assert.h>

#include <deque>
#include <chrono>
#include <future>
#include <map>
#include <string>
#include <vector>

#ifdef NDEBUG
#error This test requires active assertions; compile with -UNDEBUG.
#endif

using namespace gesher::webview;

namespace {

class FakeWebView2 final : public ICoreWebView2 {
 public:
  struct PendingAddScript {
    std::wstring script;
    Com<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler> handler;
  };

  struct NavigationRecord {
    std::wstring kind;
    std::wstring target;
    std::vector<std::wstring> active_scripts;
  };

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG remaining = --refs_;
    if (remaining == 0) delete this;
    return remaining;
  }

  HRESULT STDMETHODCALLTYPE get_Settings(ICoreWebView2Settings**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Source(LPWSTR*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR uri) override {
    navigations.push_back({L"navigate", uri ? uri : L"", ActiveScripts()});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE NavigateToString(LPCWSTR htmlContent) override {
    navigations.push_back({L"navigateToString", htmlContent ? htmlContent : L"", ActiveScripts()});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE add_NavigationStarting(
      ICoreWebView2NavigationStartingEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_NavigationStarting(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_ContentLoading(
      ICoreWebView2ContentLoadingEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_ContentLoading(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_SourceChanged(
      ICoreWebView2SourceChangedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_SourceChanged(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_HistoryChanged(
      ICoreWebView2HistoryChangedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_HistoryChanged(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_NavigationCompleted(
      ICoreWebView2NavigationCompletedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_NavigationCompleted(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_FrameNavigationStarting(
      ICoreWebView2NavigationStartingEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_FrameNavigationStarting(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_FrameNavigationCompleted(
      ICoreWebView2NavigationCompletedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_FrameNavigationCompleted(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_ScriptDialogOpening(
      ICoreWebView2ScriptDialogOpeningEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_ScriptDialogOpening(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_PermissionRequested(
      ICoreWebView2PermissionRequestedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_PermissionRequested(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_ProcessFailed(
      ICoreWebView2ProcessFailedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_ProcessFailed(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE AddScriptToExecuteOnDocumentCreated(
      LPCWSTR javaScript,
      ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler* handler) override {
    ++add_calls;
    if (FAILED(next_add_hr)) {
      HRESULT hr = next_add_hr;
      next_add_hr = S_OK;
      return hr;
    }
    pending_adds.push_back(
        {javaScript ? javaScript : L"",
         Com<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(handler)});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RemoveScriptToExecuteOnDocumentCreated(LPCWSTR id) override {
    ++remove_calls;
    if (FAILED(next_remove_hr)) {
      HRESULT hr = next_remove_hr;
      next_remove_hr = S_OK;
      return hr;
    }
    if (id != nullptr) installed_scripts.erase(id);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE ExecuteScript(
      LPCWSTR, ICoreWebView2ExecuteScriptCompletedHandler*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE CapturePreview(
      COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT, IStream*,
      ICoreWebView2CapturePreviewCompletedHandler*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE Reload() override {
    navigations.push_back({L"reload", L"", ActiveScripts()});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE PostWebMessageAsJson(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE PostWebMessageAsString(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_WebMessageReceived(
      ICoreWebView2WebMessageReceivedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_WebMessageReceived(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE CallDevToolsProtocolMethod(
      LPCWSTR, LPCWSTR, ICoreWebView2CallDevToolsProtocolMethodCompletedHandler*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE get_BrowserProcessId(UINT32*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_CanGoBack(BOOL*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_CanGoForward(BOOL*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GoBack() override {
    navigations.push_back({L"goBack", L"", ActiveScripts()});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GoForward() override {
    navigations.push_back({L"goForward", L"", ActiveScripts()});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDevToolsProtocolEventReceiver(
      LPCWSTR, ICoreWebView2DevToolsProtocolEventReceiver**) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE Stop() override {
    navigations.push_back({L"stop", L"", ActiveScripts()});
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE add_NewWindowRequested(
      ICoreWebView2NewWindowRequestedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_NewWindowRequested(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_DocumentTitleChanged(
      ICoreWebView2DocumentTitleChangedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_DocumentTitleChanged(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE get_DocumentTitle(LPWSTR*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE AddHostObjectToScript(LPCWSTR, VARIANT*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RemoveHostObjectFromScript(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE OpenDevToolsWindow() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_ContainsFullScreenElementChanged(
      ICoreWebView2ContainsFullScreenElementChangedEventHandler*,
      EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_ContainsFullScreenElementChanged(
      EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE get_ContainsFullScreenElement(BOOL*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_WebResourceRequested(
      ICoreWebView2WebResourceRequestedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_WebResourceRequested(EventRegistrationToken) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE AddWebResourceRequestedFilter(
      LPCWSTR, COREWEBVIEW2_WEB_RESOURCE_CONTEXT) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE RemoveWebResourceRequestedFilter(
      LPCWSTR, COREWEBVIEW2_WEB_RESOURCE_CONTEXT) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE add_WindowCloseRequested(
      ICoreWebView2WindowCloseRequestedEventHandler*, EventRegistrationToken*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_WindowCloseRequested(EventRegistrationToken) override {
    return E_NOTIMPL;
  }

  void CompleteNextAdd(HRESULT hr, bool missing_id = false) {
    assert(!pending_adds.empty());
    PendingAddScript next = std::move(pending_adds.front());
    pending_adds.pop_front();
    std::wstring id;
    if (SUCCEEDED(hr)) {
      id = L"script-" + std::to_wstring(++next_id);
      installed_scripts[id] = next.script;
    }
    next.handler->Invoke(hr, SUCCEEDED(hr) && !missing_id ? id.c_str() : nullptr);
  }

  std::vector<std::wstring> ActiveScripts() const {
    std::vector<std::wstring> out;
    for (const auto& entry : installed_scripts) out.push_back(entry.second);
    return out;
  }

  ULONG refs_ = 1;
  int add_calls = 0;
  int remove_calls = 0;
  int next_id = 0;
  HRESULT next_add_hr = S_OK;
  HRESULT next_remove_hr = S_OK;
  std::deque<PendingAddScript> pending_adds;
  std::map<std::wstring, std::wstring> installed_scripts;
  std::vector<NavigationRecord> navigations;
};

// No browser is created: observe when production dispatch attempts creation.
class CreationProbe final : public ICoreWebView2Environment {
 public:
  bool callback_active = false;
  unsigned creations = 0;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = --refs_;
    if (!remaining) delete this;
    return remaining;
  }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(
      HWND, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*) override {
    assert(!callback_active && "creation must leave the SDK completion frame");
    ++creations;
    return E_FAIL;
  }
  HRESULT STDMETHODCALLTYPE CreateWebResourceResponse(
      IStream*, int, LPCWSTR, LPCWSTR, ICoreWebView2WebResourceResponse**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_BrowserVersionString(LPWSTR*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_NewBrowserVersionAvailable(
      ICoreWebView2NewBrowserVersionAvailableEventHandler*, EventRegistrationToken*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_NewBrowserVersionAvailable(EventRegistrationToken) override { return E_NOTIMPL; }
 private:
  ULONG refs_ = 1;
};

// A ProcessFailed event's args as WebView2 gives them, at each SDK level: `level`
// 1 answers only ICoreWebView2ProcessFailedEventArgs, 2 also ...Args2, 3 also
// ...Args3. The strings are CoTaskMemAlloc'd, as WebView2's are (the caller frees).
LPWSTR CoCopy(const wchar_t* text) {
  const size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
  auto* copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
  assert(copy != nullptr);
  memcpy(copy, text, bytes);
  return copy;
}

class FakeProcessFailedArgs final : public ICoreWebView2ProcessFailedEventArgs3 {
 public:
  explicit FakeProcessFailedArgs(int level) : level_(level) {}
  const wchar_t* module = L"C:\\Windows\\System32\\injected.dll";
  HRESULT module_result = S_OK;
  COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
  COREWEBVIEW2_PROCESS_FAILED_REASON reason = COREWEBVIEW2_PROCESS_FAILED_REASON_CRASHED;
  const wchar_t* description = L"";
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    *out = nullptr;
    if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2ProcessFailedEventArgs) ||
        (level_ >= 2 && IsEqualIID(iid, IID_ICoreWebView2ProcessFailedEventArgs2)) ||
        (level_ >= 3 && IsEqualIID(iid, IID_ICoreWebView2ProcessFailedEventArgs3))) {
      *out = static_cast<ICoreWebView2ProcessFailedEventArgs3*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = --refs_;
    if (!remaining) delete this;
    return remaining;
  }
  HRESULT STDMETHODCALLTYPE get_ProcessFailedKind(COREWEBVIEW2_PROCESS_FAILED_KIND* value) override {
    *value = kind;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Reason(COREWEBVIEW2_PROCESS_FAILED_REASON* value) override {
    *value = reason;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ExitCode(int* exit_code) override {
    *exit_code = static_cast<int>(0xc0000005u);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ProcessDescription(LPWSTR* value) override {
    *value = CoCopy(description);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_FrameInfosForFailedProcess(ICoreWebView2FrameInfoCollection**) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE get_FailureSourceModulePath(LPWSTR* value) override {
    *value = nullptr;
    if (FAILED(module_result)) return module_result;
    *value = CoCopy(module);
    return S_OK;
  }
  ULONG refs() const { return refs_; }

 private:
  int level_;
  ULONG refs_ = 1;
};

// An environment that answers ICoreWebView2Environment11 (FailureReportFolderPath)
// when `level` is 11, and only ICoreWebView2Environment otherwise.
class FakeFailureEnvironment final : public ICoreWebView2Environment11 {
 public:
  explicit FakeFailureEnvironment(int level) : level_(level) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    *out = nullptr;
    if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2Environment) ||
        (level_ >= 11 && IsEqualIID(iid, IID_ICoreWebView2Environment11))) {
      *out = static_cast<ICoreWebView2Environment11*>(this);
      AddRef();
      return S_OK;
    }
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = --refs_;
    if (!remaining) delete this;
    return remaining;
  }
  HRESULT STDMETHODCALLTYPE get_FailureReportFolderPath(LPWSTR* value) override {
    *value = CoCopy(L"C:\\Data\\app_webview\\EBWebView\\Crashpad\\reports");
    return S_OK;
  }
  // Nothing else is called.
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(
      HWND, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateWebResourceResponse(
      IStream*, int, LPCWSTR, LPCWSTR, ICoreWebView2WebResourceResponse**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_BrowserVersionString(LPWSTR*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_NewBrowserVersionAvailable(
      ICoreWebView2NewBrowserVersionAvailableEventHandler*, EventRegistrationToken*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_NewBrowserVersionAvailable(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateWebResourceRequest(
      LPCWSTR, LPCWSTR, IStream*, LPCWSTR, ICoreWebView2WebResourceRequest**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2CompositionController(
      HWND, ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2PointerInfo(ICoreWebView2PointerInfo**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetAutomationProviderForWindow(HWND, IUnknown**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_BrowserProcessExited(
      ICoreWebView2BrowserProcessExitedEventHandler*, EventRegistrationToken*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_BrowserProcessExited(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreatePrintSettings(ICoreWebView2PrintSettings**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_UserDataFolder(LPWSTR*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_ProcessInfosChanged(
      ICoreWebView2ProcessInfosChangedEventHandler*, EventRegistrationToken*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_ProcessInfosChanged(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetProcessInfos(ICoreWebView2ProcessInfoCollection**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateContextMenuItem(
      LPCWSTR, IStream*, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND, ICoreWebView2ContextMenuItem**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2ControllerOptions(ICoreWebView2ControllerOptions**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2ControllerWithOptions(
      HWND, ICoreWebView2ControllerOptions*, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2CompositionControllerWithOptions(
      HWND, ICoreWebView2ControllerOptions*,
      ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler*) override { return E_NOTIMPL; }
  ULONG refs() const { return refs_; }

 private:
  int level_;
  ULONG refs_ = 1;
};

void OnSta(std::function<void()> fn) {
  auto completion = std::make_shared<std::promise<void>>();
  auto done = completion->get_future();
  PostToWebViewThread([fn = std::move(fn), completion] {
    fn();
    completion->set_value();
  });
  assert(done.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
  done.get();
}

void DispatchOnReady(const std::shared_ptr<Host::Impl>& impl, std::function<void(Host::Impl*)> fn) {
  DoAfterDocumentScript(impl, std::move(fn));
  OnSta([] {});
}

void DispatchNavigation(const std::shared_ptr<Host::Impl>& impl, std::function<void(Host::Impl*)> fn) {
  DoNavigation(impl, std::move(fn));
  OnSta([] {});
}

void DrainPending(const std::shared_ptr<Host::Impl>& impl) {
  OnSta([impl] { impl->ready = true; DrainPendingOperations(impl.get()); });
}

void CompleteAdd(FakeWebView2* fake, HRESULT hr, bool missing_id = false) {
  OnSta([=] { fake->CompleteNextAdd(hr, missing_id); });
}

class ErrorListener final : public Listener {
 public:
  int failures = 0;
  void OnEvent(int32_t type, int64_t, int32_t, const std::wstring&, const std::wstring&,
               const std::wstring&, const std::vector<uint8_t>*) override {
    if (type == kFailed) ++failures;
  }
  bool OnNavigationStarting(const std::wstring&, bool, bool, int64_t) override { return false; }
  void OnResourceRequest(int64_t, const std::wstring&, const std::wstring&, const std::wstring&,
                         int32_t, bool) override {}
  std::wstring OnBridgeCall(const std::wstring&, const std::wstring&, const std::wstring&) override { return L""; }
  void OnDestroyed() override {}
};

size_t NavigationCount(FakeWebView2* fake) {
  return std::count_if(fake->navigations.begin(), fake->navigations.end(), [](const auto& record) {
    return record.kind != L"stop";
  });
}

void PendingStartupCoalescingAndOrdering() {
  auto impl = std::make_shared<Host::Impl>();
  auto* fake = new FakeWebView2();
  impl->webview = Com<ICoreWebView2>(fake, false);

  const std::wstring script1 = L"Object.defineProperty(window, 'localStorage', {value: null});";
  const std::wstring script2 = L"// domStorageEnabled=true";

  // Simulate !ready queue: SetDocumentScript(script1) -> SetDocumentScript(script2) -> Navigate.
  DispatchOnReady(impl, [script1](Host::Impl* i) {
    ApplyDocumentScript(i, script1);
  });
  DispatchOnReady(impl, [script2](Host::Impl* i) {
    ApplyDocumentScript(i, script2);
  });
  DispatchNavigation(impl, [](Host::Impl* i) {
    i->webview->Navigate(L"https://app.example/index.html");
  });

  DrainPending(impl);

  // Only script1 is in flight; Navigate must wait for script1 and script2.
  assert(fake->add_calls == 1);
  assert(fake->pending_adds.size() == 1);
  assert(fake->pending_adds.front().script == script1);
  assert(fake->navigations.empty());
  assert(impl->document_script_in_flight);

  // Completing script1 installs script1, immediately removes it, and starts script2.
  CompleteAdd(fake, S_OK);
  assert(fake->remove_calls == 1);
  assert(fake->add_calls == 2);
  assert(fake->pending_adds.size() == 1);
  assert(fake->pending_adds.front().script == script2);
  assert(fake->navigations.empty());
  assert(impl->document_script_in_flight);

  // Completing script2 installs script2 and flushes Navigate with ONLY script2 active.
  CompleteAdd(fake, S_OK);
  assert(!impl->document_script_in_flight);
  assert(fake->navigations.size() == 1);
  assert(fake->navigations[0].kind == L"navigate");
  assert(fake->navigations[0].target == L"https://app.example/index.html");
  assert(fake->navigations[0].active_scripts == std::vector<std::wstring>{script2});
}

void InterleavedNavigationsAndEmptyClear() {
  auto impl = std::make_shared<Host::Impl>();
  auto* fake = new FakeWebView2();
  impl->webview = Com<ICoreWebView2>(fake, false);
  impl->ready = true;

  DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"s1"); });
  DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Navigate(L"https://example.test/1"); });
  DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"s2"); });
  DispatchNavigation(impl, [](Host::Impl* i) { i->webview->NavigateToString(L"<h1>two</h1>"); });
  DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L""); });
  DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Reload(); });

  assert(fake->navigations.empty());

  CompleteAdd(fake, S_OK);
  assert(fake->navigations.size() == 1);
  assert(fake->navigations[0].kind == L"navigate");
  assert(fake->navigations[0].active_scripts == std::vector<std::wstring>{L"s1"});
  assert(fake->remove_calls == 1);
  assert(fake->pending_adds.size() == 1);
  assert(fake->pending_adds.front().script == L"s2");

  CompleteAdd(fake, S_OK);
  assert(fake->navigations.size() == 3);
  assert(fake->navigations[1].kind == L"navigateToString");
  assert(fake->navigations[1].active_scripts == std::vector<std::wstring>{L"s2"});
  assert(fake->navigations[2].kind == L"reload");
  assert(fake->navigations[2].active_scripts.empty());
  assert(!impl->document_script_in_flight);
}

void ScriptFailuresBlockDependentNavigation() {
  // Async failure, immediate failure, startup failure, missing ID, and old-script removal failure.
  for (int mode = 0; mode < 5; ++mode) {
    auto impl = std::make_shared<Host::Impl>();
    auto* fake = new FakeWebView2();
    ErrorListener listener;
    impl->listener = &listener;
    impl->webview = Com<ICoreWebView2>(fake, false);
    impl->ready = mode != 2;
    if (mode == 4) {
      DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"old-settings"); });
      CompleteAdd(fake, S_OK);
      fake->next_remove_hr = E_FAIL;
    }
    if (mode == 1 || mode == 2) fake->next_add_hr = E_FAIL;
    DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"required-settings"); });
    DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Navigate(L"https://example.test/never"); });
    if (!impl->ready) DrainPending(impl);
    if (!fake->pending_adds.empty()) CompleteAdd(fake, mode == 3 ? S_OK : E_FAIL, mode == 3);
    assert(listener.failures == 1);
    assert(impl->failed && !impl->document_script_in_flight);
    assert(NavigationCount(fake) == 0);
    assert(impl->document_script_waiters.empty());
  }
}

void StopCancelsQueuedLoadsAndPreservesSettings() {
  for (bool ready : {false, true}) {
    auto impl = std::make_shared<Host::Impl>();
    auto* fake = new FakeWebView2();
    impl->webview = Com<ICoreWebView2>(fake, false);
    impl->ready = ready;
    DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"first-settings"); });
    DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Navigate(L"https://example.test/canceled"); });
    DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"last-settings"); });
    OnSta([impl] { StopNavigation(impl.get()); });
    assert(fake->navigations.size() == 1 && fake->navigations[0].kind == L"stop");
    if (!ready) DrainPending(impl);
    CompleteAdd(fake, S_OK);
    CompleteAdd(fake, S_OK);
    assert(NavigationCount(fake) == 0);
    assert(fake->ActiveScripts() == std::vector<std::wstring>{L"last-settings"});
    DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Navigate(L"https://example.test/new"); });
    assert(NavigationCount(fake) == 1 && fake->navigations.back().target == L"https://example.test/new");
  }
  auto impl = std::make_shared<Host::Impl>();
  auto* fake = new FakeWebView2();
  impl->webview = Com<ICoreWebView2>(fake, false);
  impl->ready = true;
  DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Navigate(L"https://example.test/active"); });
  DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"new-settings"); });
  OnSta([impl] { StopNavigation(impl.get()); });
  assert(fake->navigations.back().kind == L"stop" && fake->pending_adds.size() == 1);
  CompleteAdd(fake, S_OK);
}

void ClosingOrFailedDropsWaiters() {
  auto impl = std::make_shared<Host::Impl>();
  auto* fake = new FakeWebView2();
  impl->webview = Com<ICoreWebView2>(fake, false);
  impl->ready = true;

  DispatchOnReady(impl, [](Host::Impl* i) { ApplyDocumentScript(i, L"s1"); });
  DispatchNavigation(impl, [](Host::Impl* i) { i->webview->Navigate(L"https://example.test/never"); });
  assert(impl->document_script_waiters.size() == 1);

  OnSta([impl] { Fail(impl.get(), E_FAIL, L"test fail"); });
  assert(!impl->document_script_in_flight);
  assert(impl->document_script_waiters.empty());

  CompleteAdd(fake, S_OK);
  assert(fake->navigations.empty());
  assert(impl->document_script_id.empty());
}

void ControllerCompletionLeavesCallback() {
  for (int mode = 0; mode < 4; ++mode) {
    auto impl = std::make_shared<Host::Impl>();
    auto* probe = new CreationProbe();
    ErrorListener listener;
    impl->env = Com<ICoreWebView2Environment>(probe, false);
    impl->listener = &listener;
    OnSta([&] {
      assert(!g_controller_busy && g_controller_queue.empty());
      // Extension completion may arrive during the first controller's setup,
      // or later. Neither order may start another creation in its SDK frame.
      g_auth_install = mode == 1 ? AuthInstall::kPending : AuthInstall::kReady;
      g_auth_install_deadline = GetTickCount64() + 15000;
      g_controller_busy = true;
      g_controller_queue.push_back(impl);
      probe->callback_active = true;
      HWND tasks = nullptr;
      if (mode >= 2) {
        std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
        if (mode == 2) g_thread_phase = ThreadPhase::kClosing;
        else { tasks = g_task_window; g_task_window = nullptr; }
      }
      auto completed = GESHER_CALLBACK(ICoreWebView2CallDevToolsProtocolMethodCompletedHandler,
          [&](HRESULT, LPCWSTR) -> HRESULT {
            ControllerDone();
            // The same lease must cover an arbitrary SDK completion, not
            // only CreateController/AddBrowserExtension callbacks.
            MSG message{};
            while (PeekMessageW(&message, nullptr, kRunTask, kRunTask, PM_REMOVE))
              DispatchMessageW(&message);
            assert(!probe->creations && g_controller_busy);
            return S_OK;
          });
      completed->Invoke(S_OK, nullptr);
      // Model the SDK's tail after Invoke returned: depth is zero, but its
      // outer dispatch frame is still active and can pump posted messages.
      MSG tail{};
      while (PeekMessageW(&tail, nullptr, kRunTask, kRunTask, PM_REMOVE))
        DispatchMessageW(&tail);
      assert(!probe->creations);
      assert(g_controller_busy == (mode != 3));
      if (mode >= 2) {
        std::lock_guard<std::mutex> lock(g_lifecycle_mutex);
        if (mode == 2) g_thread_phase = ThreadPhase::kRunning;
        else g_task_window = tasks;
      }
      probe->callback_active = false;
    });
    OnSta([&] {
      if (mode == 1) {
        assert(!probe->creations && !g_controller_busy && g_controller_queue.size() == 1);
        probe->callback_active = true;
        AuthInstalled(E_FAIL, nullptr);
        assert(!probe->creations);
        probe->callback_active = false;
      }
    });
    // A failed creation itself posts a completion. Drain both continuations.
    OnSta([] {});
    OnSta([&] {
      assert(probe->creations == (mode == 3 ? 0u : 1u));
      assert(listener.failures == 1 && impl->failed);
      assert(!g_controller_busy && g_controller_queue.empty());
      g_auth_install = AuthInstall::kNone;
      g_auth_install_error = S_OK;
      g_auth_install_deadline = 0;
    });
  }
}

void ControllerWaitsForCompleteSetup() {
  for (bool failure : {false, true}) {
    auto first = std::make_shared<Host::Impl>();
    first->listener = &g_null_listener;
    auto second = std::make_shared<Host::Impl>();
    auto* probe = new CreationProbe();
    ErrorListener listener;
    second->env = Com<ICoreWebView2Environment>(probe, false);
    second->listener = &listener;
    OnSta([&] {
      assert(!g_controller_busy && g_controller_queue.empty());
      g_auth_install = AuthInstall::kReady;
      g_controller_initializing = first;
      g_controller_busy = true;
      g_controller_queue.push_back(second);
      ControllerDone();
    });
    OnSta([&] {
      assert(!g_controller_busy && !probe->creations && g_controller_queue.size() == 1);
      // Auth extension registration alone is not readiness. Exercise the
      // production terminal paths once its asynchronous setup actually ends.
      if (failure) Fail(first.get(), E_FAIL, L"setup failed");
      else ReadyController(first);
    });
    OnSta([] {});
    OnSta([] {});
    OnSta([&] {
      assert(probe->creations == 1 && listener.failures == 1);
      assert(!g_controller_busy && g_controller_queue.empty() && g_controller_initializing.expired());
      g_auth_install = AuthInstall::kNone;
    });
  }
}

// ProcessFailed's log detail through the production ProcessFailedDetail: each
// field only when the runtime's interface answers it, nothing for an older one,
// the module's file name before the path fields, crash_reports only for a browser
// or renderer exit or a crash, and every interface queried is released.
void ProcessFailedDetailFields() {
  const std::wstring kModule = L" module_file=injected.dll module=C:\\Windows\\System32\\injected.dll";
  const std::wstring kReports = L" crash_reports=C:\\Data\\app_webview\\EBWebView\\Crashpad\\reports";
  struct Case {
    int args_level;
    int env_level;
    HRESULT module_result = S_OK;
    COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
    COREWEBVIEW2_PROCESS_FAILED_REASON reason = COREWEBVIEW2_PROCESS_FAILED_REASON_CRASHED;
    const wchar_t* description = L"";
    const wchar_t* module = L"C:\\Windows\\System32\\injected.dll";
  };
  auto detail = [](const Case& c) {
    auto* args = new FakeProcessFailedArgs(c.args_level);
    args->module_result = c.module_result;
    args->kind = c.kind;
    args->reason = c.reason;
    args->description = c.description;
    args->module = c.module;
    FakeFailureEnvironment* env = c.env_level ? new FakeFailureEnvironment(c.env_level) : nullptr;
    const std::wstring result = ProcessFailedDetail(args, env);
    assert(args->refs() == 1);
    args->Release();
    if (env) {
      assert(env->refs() == 1);
      env->Release();
    }
    return result;
  };
  // An empty process description is left out, as before.
  assert(detail({3, 11}) == L"reason=3 exit=0xc0000005" + kModule + kReports);
  assert(detail({3, 1}) == L"reason=3 exit=0xc0000005" + kModule);
  assert(detail({3, 0}) == L"reason=3 exit=0xc0000005" + kModule);
  assert(detail({2, 11}) == L"reason=3 exit=0xc0000005" + kReports);
  assert(detail({2, 1}) == L"reason=3 exit=0xc0000005");
  assert(detail({1, 1}).empty());
  // Without ...Args2 the reason is unknown; a browser exit still gets the folder.
  assert(detail({1, 11}) == kReports.substr(1));
  // The runtime does not know the module: no field, the others stay.
  assert(detail({3, 11, E_FAIL}) == L"reason=3 exit=0xc0000005" + kReports);
  // A process description with spaces: every field in order, one space apart,
  // the path fields last.
  {
    Case c{3, 11};
    c.description = L"Microsoft Edge WebView2";
    assert(detail(c) ==
           L"reason=3 exit=0xc0000005 process=Microsoft Edge WebView2" + kModule + kReports);
  }
  // A renderer exit gets the folder too.
  {
    Case c{3, 11};
    c.kind = COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED;
    c.reason = COREWEBVIEW2_PROCESS_FAILED_REASON_TERMINATED;
    assert(detail(c) == L"reason=2 exit=0xc0000005" + kModule + kReports);
  }
  // A utility, GPU or unresponsive event gets the folder only when it crashed.
  {
    Case c{3, 11};
    c.kind = COREWEBVIEW2_PROCESS_FAILED_KIND_UTILITY_PROCESS_EXITED;
    c.reason = COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED;
    c.description = L"Network Service";
    assert(detail(c) == L"reason=0 exit=0xc0000005 process=Network Service" + kModule);
    c.kind = COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE;
    c.reason = COREWEBVIEW2_PROCESS_FAILED_REASON_UNRESPONSIVE;
    c.description = L"";
    assert(detail(c) == L"reason=1 exit=0xc0000005" + kModule);
    c.kind = COREWEBVIEW2_PROCESS_FAILED_KIND_GPU_PROCESS_EXITED;
    c.reason = COREWEBVIEW2_PROCESS_FAILED_REASON_CRASHED;
    assert(detail(c) == L"reason=3 exit=0xc0000005" + kModule + kReports);
    // Without ...Args2 the reason is unknown, so a GPU exit gets no folder.
    c.args_level = 1;
    assert(detail(c).empty());
  }
  // module_file is the name after the last separator, either kind; a bare name
  // is both fields; a path ending in a separator gives no file name.
  {
    Case c{3, 0};
    c.module = L"C:/Program Files/Thing/hook.dll";
    assert(detail(c) ==
           L"reason=3 exit=0xc0000005 module_file=hook.dll module=C:/Program Files/Thing/hook.dll");
    c.module = L"hook.dll";
    assert(detail(c) == L"reason=3 exit=0xc0000005 module_file=hook.dll module=hook.dll");
    c.module = L"C:\\Thing\\";
    assert(detail(c) == L"reason=3 exit=0xc0000005 module=C:\\Thing\\");
  }
  assert(ProcessFailedDetail(nullptr, nullptr).empty());
}

}  // namespace

int main() {
  ProcessFailedDetailFields();
  PendingStartupCoalescingAndOrdering();
  InterleavedNavigationsAndEmptyClear();
  ScriptFailuresBlockDependentNavigation();
  StopCancelsQueuedLoadsAndPreservesSettings();
  ClosingOrFailedDropsWaiters();
  ControllerCompletionLeavesCallback();
  ControllerWaitsForCompleteSetup();
  assert(Host::ShutdownIdle(10000) == 1);
  puts("webview_document_script_test: actual startup, script, cancellation, failure, and lifecycle queues and process failure detail passed");
}
