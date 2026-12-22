// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Windows host contracts for compat/devices/hello_key_win.cc (ADR 0102 step 2), run
// without showing any UI:
//  - against Windows itself: IsSupportedAsync answers (a runner has no Windows Hello, and
//    Wine answers false), opening a credential that does not exist never succeeds, and a
//    create or sign for a process that owns no foreground window never starts:
//    kNotForeground, no dialog, no Windows call;
//  - against a controlled WinRT boundary (internal::SetBoundary): fake activation
//    factories, KeyCredentialManager, credentials, results, buffers and asynchronous
//    operations script every KeyCredentialStatus, failing HRESULTs, an unknown status,
//    cancellation (honored late, refused, ignored), bringing the dialog to the front, and
//    the reference counts of everything handed out.
// tests/biometrics/hello_key_probe.cc covers the real dialog by hand.

#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "hello_key_abi.h"
#include "hello_key_win.h"

namespace abi = gesher::devices::hello_key::abi;
namespace winrt = gesher::devices::winrt;
namespace hk = gesher::devices::hello_key;

static int failures, checks;

static void Check(bool ok, const char* what) {
  checks++;
  if (!ok) failures++;
  printf("%s %s\n", ok ? "PASS" : "FAIL", what);
  fflush(stdout);
}

namespace {

const IID kIidUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const IID kIidInspectable = {0xAF86E2E0, 0xB12D, 0x4C6A, {0x9C, 0x5A, 0xD7, 0xAA, 0x65, 0x10, 0x1E, 0x90}};
// The pinned llvm-mingw headers do not define this WinRT HRESULT.
constexpr HRESULT kIllegalStateChange = static_cast<HRESULT>(0x8000000Du);
constexpr HRESULT kIllegalMethodCall = static_cast<HRESULT>(0x8000000Eu);

// Reference counting of the fakes: they live on the stack (or are deleted at zero
// when `heap`), and a test checks that every reference the backend took was dropped.
#define FAKE_REFCOUNT                                                    \
  std::atomic<ULONG> refs{1};                                            \
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }           \
  HRESULT STDMETHODCALLTYPE GetIids(ULONG*, IID**) override { return E_NOTIMPL; } \
  HRESULT STDMETHODCALLTYPE GetRuntimeClassName(winrt::HSTRING*) override { return E_NOTIMPL; } \
  HRESULT STDMETHODCALLTYPE GetTrustLevel(int*) override { return E_NOTIMPL; }

std::atomic<int> live_buffers{0};

class FakeBuffer final : public abi::IBuffer {
 public:
  explicit FakeBuffer(std::vector<BYTE> data) : bytes(std::move(data)) { live_buffers++; }
  ~FakeBuffer() { live_buffers--; }
  FakeBuffer(const FakeBuffer&) = delete;
  FakeBuffer& operator=(const FakeBuffer&) = delete;
  std::vector<BYTE> bytes;
  FAKE_REFCOUNT
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (IsEqualIID(iid, kIidUnknown) || IsEqualIID(iid, kIidInspectable)) {
      *out = this;
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG left = --refs;
    if (left == 0) delete this;
    return left;
  }
};

// IAsyncOperation<T> (and, for T = int, an IAsyncAction) whose course the test scripts.
template <typename T>
class FakeAsync final : public winrt::IAsyncOperation<T>, public winrt::IAsyncInfo {
 public:
  enum class OnCancel { kComplete, kFail, kIgnore };
  OnCancel on_cancel = OnCancel::kComplete;
  DWORD cancel_delay_ms = 0;
  std::atomic<int> status{abi::kAsyncCompleted};
  HRESULT error_code = S_OK;
  HRESULT results_hr = S_OK;
  T result{};
  std::atomic<int> cancels{0}, closes{0}, results_read{0};
  FAKE_REFCOUNT

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
    if (IsEqualIID(iid, kIidUnknown)) {
      *out = static_cast<winrt::IAsyncOperation<T>*>(this);
    } else if (IsEqualIID(iid, winrt::IID_IAsyncInfo)) {
      *out = static_cast<winrt::IAsyncInfo*>(this);
    } else {
      *out = nullptr;
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }

  HRESULT STDMETHODCALLTYPE put_Completed(IUnknown*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Completed(IUnknown**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetResults(T* value) override {
    results_read++;
    if (FAILED(results_hr)) return results_hr;
    *value = result;
    if constexpr (std::is_pointer_v<T>) {
      if (result != nullptr) result->AddRef();
    }
    return S_OK;
  }

  HRESULT STDMETHODCALLTYPE get_Id(UINT32*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Status(int* value) override {
    ULONGLONG at = cancel_at_.load();
    if (at != 0 && GetTickCount64() >= at) status = abi::kAsyncCanceled;
    *value = status;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_ErrorCode(HRESULT* code) override {
    *code = error_code;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Cancel() override {
    cancels++;
    if (on_cancel == OnCancel::kFail) return E_FAIL;
    if (on_cancel == OnCancel::kComplete) cancel_at_ = GetTickCount64() + cancel_delay_ms;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE Close() override {
    closes++;
    return status == abi::kAsyncStarted ? kIllegalStateChange : S_OK;
  }

 private:
  std::atomic<ULONGLONG> cancel_at_{0};
};

class FakeBuffers final : public abi::ICryptographicBufferStatics {
 public:
  HRESULT create_hr = S_OK;
  HRESULT copy_hr = S_OK;
  FAKE_REFCOUNT
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE Compare(abi::IBuffer*, abi::IBuffer*, boolean*) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE GenerateRandom(UINT32, abi::IBuffer**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GenerateRandomNumber(UINT32*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateFromByteArray(UINT32 size, BYTE* value,
                                                abi::IBuffer** buffer) override {
    *buffer = nullptr;
    if (FAILED(create_hr)) return create_hr;
    *buffer = new FakeBuffer(std::vector<BYTE>(value, value + size));
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CopyToByteArray(abi::IBuffer* buffer, UINT32* size,
                                            BYTE** value) override {
    *size = 0;
    *value = nullptr;
    if (FAILED(copy_hr)) return copy_hr;
    const std::vector<BYTE>& bytes = static_cast<FakeBuffer*>(buffer)->bytes;
    if (bytes.empty()) return S_OK;
    *value = static_cast<BYTE*>(CoTaskMemAlloc(bytes.size()));
    if (*value == nullptr) return E_OUTOFMEMORY;
    memcpy(*value, bytes.data(), bytes.size());
    *size = static_cast<UINT32>(bytes.size());
    return S_OK;
  }
};

class FakeOperationResult final : public abi::IKeyCredentialOperationResult {
 public:
  int status = 0;
  std::vector<BYTE> signature;
  HRESULT result_hr = S_OK;
  FAKE_REFCOUNT
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE get_Result(abi::IBuffer** value) override {
    *value = nullptr;
    if (FAILED(result_hr)) return result_hr;
    *value = new FakeBuffer(signature);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Status(int* value) override {
    *value = status;
    return S_OK;
  }
};

using SignAsync = FakeAsync<abi::IKeyCredentialOperationResult*>;

class FakeCredential final : public abi::IKeyCredential {
 public:
  std::vector<BYTE> spki{0x30, 0x82, 0x01, 0x22, 0x30, 0x0d};
  HRESULT retrieve_hr = S_OK;
  int blob_type = -1;
  HRESULT sign_hr = S_OK;
  SignAsync* sign_op = nullptr;
  std::vector<BYTE> signed_data;
  std::atomic<int> sign_calls{0};
  FAKE_REFCOUNT
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE get_Name(winrt::HSTRING*) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RetrievePublicKeyWithDefaultBlobType(abi::IBuffer**) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE RetrievePublicKeyWithBlobType(int type, abi::IBuffer** value) override {
    blob_type = type;
    *value = nullptr;
    if (FAILED(retrieve_hr)) return retrieve_hr;
    *value = new FakeBuffer(spki);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RequestSignAsync(abi::IBuffer* data, abi::SignOperation** value) override {
    sign_calls++;
    signed_data = static_cast<FakeBuffer*>(data)->bytes;
    *value = nullptr;
    if (FAILED(sign_hr)) return sign_hr;
    sign_op->AddRef();
    *value = sign_op;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetAttestationAsync(IUnknown**) override { return E_NOTIMPL; }
};

class FakeRetrievalResult final : public abi::IKeyCredentialRetrievalResult {
 public:
  int status = 0;
  abi::IKeyCredential* credential = nullptr;
  FAKE_REFCOUNT
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  HRESULT STDMETHODCALLTYPE get_Credential(abi::IKeyCredential** value) override {
    *value = credential;
    if (credential != nullptr) credential->AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Status(int* value) override {
    *value = status;
    return S_OK;
  }
};

using RetrievalAsync = FakeAsync<abi::IKeyCredentialRetrievalResult*>;

class FakeManager final : public abi::IKeyCredentialManagerStatics {
 public:
  FakeAsync<boolean>* supported_op = nullptr;
  RetrievalAsync* create_op = nullptr;
  RetrievalAsync* open_op = nullptr;
  FakeAsync<int>* delete_op = nullptr;
  HRESULT call_hr = S_OK;
  std::wstring last_name;
  int last_option = -1;
  std::atomic<int> calls{0};
  FAKE_REFCOUNT
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  template <typename Op, typename Out>
  HRESULT Hand(Op* op, Out** value) {
    calls++;
    *value = nullptr;
    if (FAILED(call_hr)) return call_hr;
    op->AddRef();
    *value = op;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE IsSupportedAsync(winrt::IAsyncOperation<boolean>** value) override {
    return Hand(supported_op, value);
  }
  HRESULT STDMETHODCALLTYPE RenewAttestationAsync(IUnknown**) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE RequestCreateAsync(winrt::HSTRING name, int option,
                                               abi::RetrievalOperation** value) override {
    last_name = winrt::StringOf(name);
    last_option = option;
    return Hand(create_op, value);
  }
  HRESULT STDMETHODCALLTYPE OpenAsync(winrt::HSTRING name, abi::RetrievalOperation** value) override {
    last_name = winrt::StringOf(name);
    return Hand(open_op, value);
  }
  HRESULT STDMETHODCALLTYPE DeleteAsync(winrt::HSTRING name, IUnknown** value) override {
    last_name = winrt::StringOf(name);
    calls++;
    *value = nullptr;
    if (FAILED(call_hr)) return call_hr;
    delete_op->AddRef();
    *value = static_cast<winrt::IAsyncOperation<int>*>(delete_op);
    return S_OK;
  }
};

// The controlled boundary.
FakeManager* g_manager = nullptr;
FakeBuffers* g_buffers = nullptr;
HRESULT g_factory_hr = S_OK;
std::atomic<int> g_factory_calls{0};
HWND g_owner = nullptr;
DWORD g_owner_pid = 0;
HWND g_prompt = nullptr;
std::atomic<bool> g_front_result{true};
std::atomic<int> g_front_calls{0};
HWND g_front_prompt = nullptr, g_front_owner = nullptr;
DWORD g_front_pid = 0;

HRESULT FakeFactory(const wchar_t* class_name, const IID& iid, void** factory) {
  g_factory_calls++;
  *factory = nullptr;
  if (FAILED(g_factory_hr)) return g_factory_hr;
  if (wcscmp(class_name, abi::kKeyCredentialManager) == 0 &&
      IsEqualIID(iid, abi::IID_IKeyCredentialManagerStatics) && g_manager != nullptr) {
    g_manager->AddRef();
    *factory = static_cast<abi::IKeyCredentialManagerStatics*>(g_manager);
    return S_OK;
  }
  if (wcscmp(class_name, abi::kCryptographicBuffer) == 0 &&
      IsEqualIID(iid, abi::IID_ICryptographicBufferStatics) && g_buffers != nullptr) {
    g_buffers->AddRef();
    *factory = static_cast<abi::ICryptographicBufferStatics*>(g_buffers);
    return S_OK;
  }
  return REGDB_E_CLASSNOTREG;
}

HWND FakeOwner(DWORD pid) {
  g_owner_pid = pid;
  return g_owner;
}

HWND FakePrompt() {
  return g_prompt;
}

bool FakeFront(HWND prompt, HWND owner, DWORD pid) {
  g_front_calls++;
  g_front_prompt = prompt;
  g_front_owner = owner;
  g_front_pid = pid;
  return g_front_result.load();
}

void UseFakes() {
  hk::internal::Boundary b{};
  b.activation_factory = FakeFactory;
  b.owner_window = FakeOwner;
  b.prompt_window = FakePrompt;
  b.bring_to_front = FakeFront;
  hk::internal::SetBoundary(b);
}

HWND FakeWindow(uintptr_t value) {
  return reinterpret_cast<HWND>(value);
}

const wchar_t kName[] = L"Gesher keystore test";
constexpr size_t kNameLength = sizeof(kName) / sizeof(kName[0]) - 1;

// Resets the boundary's scripted state for one case.
void Fresh(FakeManager* manager, FakeBuffers* buffers) {
  g_manager = manager;
  g_buffers = buffers;
  g_factory_hr = S_OK;
  g_factory_calls = 0;
  g_owner = FakeWindow(0x1230);
  g_owner_pid = 0;
  g_prompt = nullptr;
  g_front_result = true;
  g_front_calls = 0;
  g_front_prompt = g_front_owner = nullptr;
  g_front_pid = 0;
}

struct Waiter {
  hk::Operation* op = nullptr;
  DWORD grace = hk::kCancelGraceMs;
  int result = -100;
  HRESULT hr = E_FAIL;
  std::vector<uint8_t> out;
  HRESULT apartment_hr = E_FAIL;
  APTTYPE type = APTTYPE_CURRENT;
  APTTYPEQUALIFIER qualifier = APTTYPEQUALIFIER_NONE;
  HANDLE thread = nullptr;
  ULONGLONG started = 0;
};

DWORD WINAPI AwaitThread(void* argument) {
  Waiter* w = static_cast<Waiter*>(argument);
  w->result = hk::Await(w->op, &w->out, &w->hr, w->grace);
  w->apartment_hr = CoGetApartmentType(&w->type, &w->qualifier);
  return 0;
}

void StartWaiter(Waiter* w) {
  w->started = GetTickCount64();
  w->thread = CreateThread(nullptr, 0, AwaitThread, w, 0, nullptr);
}

// True when Await returned within `limit_ms`; a waiter still blocked stays blocked (the
// process ends with ExitProcess).
bool Returned(Waiter* w, DWORD limit_ms, ULONGLONG* elapsed) {
  bool done = WaitForSingleObject(w->thread, limit_ms) == WAIT_OBJECT_0;
  *elapsed = GetTickCount64() - w->started;
  if (done) CloseHandle(w->thread);
  return done;
}

void RealWindowsContracts() {
  hk::internal::SetBoundary(hk::internal::WindowsBoundary());
  HRESULT hr = E_FAIL;
  int supported = hk::Supported(&hr);
  printf("IsSupportedAsync: %d hr=0x%08lx\n", supported, static_cast<unsigned long>(hr));
  Check((supported == 0 || supported == 1) ? hr == S_OK : (supported == -1 && FAILED(hr)),
        "Windows answers IsSupportedAsync with supported, not supported or an HRESULT");

  wchar_t name[96];
  swprintf(name, 96, L"Gesher contract test %lu-%llu", GetCurrentProcessId(), GetTickCount64());
  std::vector<uint8_t> spki;
  int opened = hk::Open(name, wcslen(name), &spki, &hr);
  printf("OpenAsync of an unused name: %d hr=0x%08lx\n", opened, static_cast<unsigned long>(hr));
  Check(opened != hk::kSuccess && spki.empty(), "a credential that was never created does not open");
  Check(opened == hk::kNotFound || opened == hk::kUnknownError ||
            (opened == hk::kFailed && FAILED(hr)),
        "and the answer is NotFound, UnknownError or an HRESULT");

  // This console test owns no window, so it is never a dialog's owner.
  int failure = hk::kSuccess;
  hk::Operation* op = hk::StartCreate(GetCurrentProcessId(), name, wcslen(name), false, &failure, &hr);
  Check(op == nullptr && failure == hk::kNotForeground && hr == S_OK,
        "a create for a process without the foreground window shows no dialog");
  const uint8_t challenge[32] = {1, 2, 3};
  op = hk::StartSign(GetCurrentProcessId(), name, wcslen(name), challenge, sizeof(challenge),
                     &failure, &hr);
  Check(op == nullptr && failure == hk::kNotForeground, "and so does a sign");
  op = hk::StartSign(0, name, wcslen(name), challenge, sizeof(challenge), &failure, &hr);
  Check(op == nullptr && failure == hk::kNotForeground, "pid 0 is never an owner");
  op = hk::StartCreate(0xFFFFFFF0u, name, wcslen(name), false, &failure, &hr);
  Check(op == nullptr && failure == hk::kNotForeground, "an unknown pid is never an owner");
}

void SupportedContracts() {
  FakeManager manager;
  FakeBuffers buffers;
  FakeAsync<boolean> op;
  manager.supported_op = &op;
  HRESULT hr = E_FAIL;

  Fresh(&manager, &buffers);
  op.result = 1;
  Check(hk::Supported(&hr) == 1 && hr == S_OK, "IsSupportedAsync true is supported");
  op.result = 0;
  Check(hk::Supported(&hr) == 0 && hr == S_OK, "IsSupportedAsync false is not supported");
  op.status = abi::kAsyncStarted + 3;  // AsyncStatus.Error
  op.error_code = HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
  Check(hk::Supported(&hr) == -1 && hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED),
        "an operation that fails reports its error code");
  op.status = abi::kAsyncCompleted;
  manager.call_hr = E_ACCESSDENIED;
  Check(hk::Supported(&hr) == -1 && hr == E_ACCESSDENIED, "a call that fails reports its HRESULT");
  manager.call_hr = S_OK;
  g_factory_hr = REGDB_E_CLASSNOTREG;
  Check(hk::Supported(&hr) == -1 && hr == REGDB_E_CLASSNOTREG,
        "without the class (old Windows) the query fails with Windows' HRESULT");
  Check(manager.refs == 1 && op.refs == 1 && buffers.refs == 1,
        "IsSupportedAsync's references are all released");
}

void OpenContracts() {
  FakeManager manager;
  FakeBuffers buffers;
  FakeCredential credential;
  FakeRetrievalResult result;
  RetrievalAsync op;
  result.credential = &credential;
  op.result = &result;
  manager.open_op = &op;
  HRESULT hr = E_FAIL;
  std::vector<uint8_t> spki;

  Fresh(&manager, &buffers);
  int r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kSuccess && hr == S_OK && spki == credential.spki,
        "Open returns the credential's public key");
  Check(manager.last_name == kName && credential.blob_type == abi::kX509SubjectPublicKeyInfo,
        "for the name given, as an X.509 SubjectPublicKeyInfo");
  Check(g_owner_pid == 0, "Open needs no owner window (no UI)");

  for (int status : {hk::kUnknownError, hk::kNotFound, hk::kUserCanceled, hk::kUserPrefersPassword,
                     hk::kAlreadyExists, hk::kSecurityDeviceLocked}) {
    result.status = status;
    r = hk::Open(kName, kNameLength, &spki, &hr);
    Check(r == status && spki.empty(), "each KeyCredentialStatus is reported as itself");
  }
  result.status = 7;
  r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kFailed && hr == E_UNEXPECTED && spki.empty(),
        "a status Windows adds later is a failure, never success");
  result.status = hk::kSuccess;

  credential.retrieve_hr = NTE_BAD_KEY;
  r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kFailed && hr == NTE_BAD_KEY && spki.empty(),
        "a public key that cannot be read fails the open");
  credential.retrieve_hr = S_OK;
  credential.spki.clear();
  r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kFailed && hr == E_UNEXPECTED, "an empty public key fails the open");
  credential.spki = {0x30, 0x01};

  result.credential = nullptr;
  r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kFailed && hr == E_POINTER, "Success without a credential is a failure");
  result.credential = &credential;

  op.results_hr = kIllegalMethodCall;
  r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kFailed && hr == kIllegalMethodCall, "GetResults failing is reported");
  op.results_hr = S_OK;
  manager.call_hr = E_NOTIMPL;
  r = hk::Open(kName, kNameLength, &spki, &hr);
  Check(r == hk::kFailed && hr == E_NOTIMPL, "OpenAsync refused (Wine) is reported");
  manager.call_hr = S_OK;

  int before = manager.calls;
  r = hk::Open(kName, 0, &spki, &hr);
  Check(r == hk::kFailed && hr == E_INVALIDARG, "an empty name is refused");
  std::wstring long_name(hk::kMaxNameLength + 1, L'x');
  r = hk::Open(long_name.c_str(), long_name.size(), &spki, &hr);
  Check(r == hk::kFailed && hr == E_INVALIDARG && manager.calls == before,
        "a name longer than Gesher's limit is refused before any Windows call");

  Check(manager.refs == 1 && buffers.refs == 1 && credential.refs == 1 && result.refs == 1 &&
            op.refs == 1 && live_buffers == 0,
        "Open's references are all released");
}

void DeleteContracts() {
  FakeManager manager;
  FakeBuffers buffers;
  FakeAsync<int> op;
  manager.delete_op = &op;
  HRESULT hr = E_FAIL;

  Fresh(&manager, &buffers);
  Check(hk::Delete(kName, kNameLength, &hr) == hk::kSuccess && hr == S_OK &&
            manager.last_name == kName,
        "DeleteAsync completing is success");
  op.status = 3;  // AsyncStatus.Error
  op.error_code = NTE_BAD_KEYSET;
  Check(hk::Delete(kName, kNameLength, &hr) == hk::kFailed && hr == NTE_BAD_KEYSET,
        "DeleteAsync failing reports Windows' HRESULT");
  op.status = abi::kAsyncCompleted;
  Check(hk::Delete(kName, 0, &hr) == hk::kFailed && hr == E_INVALIDARG, "an empty name is refused");
  Check(manager.refs == 1 && op.refs == 1, "Delete's references are all released");
}

void CreateContracts() {
  FakeManager manager;
  FakeBuffers buffers;
  FakeCredential credential;
  FakeRetrievalResult result;
  RetrievalAsync op;
  result.credential = &credential;
  op.result = &result;
  manager.create_op = &op;
  HRESULT hr = E_FAIL;
  int failure = -100;
  std::vector<uint8_t> out;

  Fresh(&manager, &buffers);
  g_owner = nullptr;
  hk::Operation* started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
  Check(started == nullptr && failure == hk::kNotForeground && hr == S_OK,
        "a create for an app that is not in front does not start");
  Check(g_owner_pid == 4242 && manager.calls == 0 && g_factory_calls == 0,
        "and asks Windows nothing");

  Fresh(&manager, &buffers);
  started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
  Check(started != nullptr && failure == hk::kSuccess && hr == S_OK, "a create starts");
  Check(manager.last_name == kName && manager.last_option == abi::kFailIfExists,
        "with the name and FailIfExists");
  int r = hk::Await(started, &out, &hr);
  Check(r == hk::kSuccess && hr == S_OK && out == credential.spki,
        "a created credential reports its public key");
  hk::Release(started);
  Check(op.closes == 1 && op.refs == 1 && credential.refs == 1 && result.refs == 1,
        "Release closes the finished operation and drops every reference");

  started = hk::StartCreate(4242, kName, kNameLength, true, &failure, &hr);
  Check(started != nullptr && manager.last_option == abi::kReplaceExisting,
        "replace asks for ReplaceExisting");
  hk::Await(started, &out, &hr);
  hk::Release(started);

  for (int status : {hk::kUserCanceled, hk::kAlreadyExists, hk::kSecurityDeviceLocked,
                     hk::kUserPrefersPassword, hk::kUnknownError}) {
    result.status = status;
    started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
    r = hk::Await(started, &out, &hr);
    Check(r == status && out.empty(), "a create's KeyCredentialStatus is reported as itself");
    hk::Release(started);
  }
  result.status = 42;
  started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
  r = hk::Await(started, &out, &hr);
  Check(r == hk::kFailed && hr == E_UNEXPECTED && out.empty(),
        "a create's unknown status is a failure");
  hk::Release(started);
  result.status = hk::kSuccess;

  op.status = 3;  // AsyncStatus.Error
  op.error_code = HRESULT_FROM_WIN32(ERROR_CANCELLED);
  started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
  r = hk::Await(started, &out, &hr);
  Check(r == hk::kFailed && hr == HRESULT_FROM_WIN32(ERROR_CANCELLED),
        "an operation that ends in error reports its error code");
  hk::Release(started);
  op.status = abi::kAsyncCompleted;

  manager.call_hr = E_NOTIMPL;
  started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
  Check(started == nullptr && failure == hk::kFailed && hr == E_NOTIMPL,
        "RequestCreateAsync refused (Wine) is reported");
  manager.call_hr = S_OK;
  g_factory_hr = REGDB_E_CLASSNOTREG;
  started = hk::StartCreate(4242, kName, kNameLength, false, &failure, &hr);
  Check(started == nullptr && failure == hk::kFailed && hr == REGDB_E_CLASSNOTREG,
        "a missing class is reported");
  g_factory_hr = S_OK;
  started = hk::StartCreate(4242, kName, 0, false, &failure, &hr);
  Check(started == nullptr && failure == hk::kFailed && hr == E_INVALIDARG,
        "an empty name is refused");

  Check(manager.refs == 1 && buffers.refs == 1 && op.refs == 1 && credential.refs == 1 &&
            result.refs == 1 && live_buffers == 0,
        "create's references are all released");
}

void SignContracts() {
  FakeManager manager;
  FakeBuffers buffers;
  FakeCredential credential;
  FakeRetrievalResult opened;
  RetrievalAsync open_op;
  FakeOperationResult signed_result;
  SignAsync sign_op;
  opened.credential = &credential;
  open_op.result = &opened;
  manager.open_op = &open_op;
  credential.sign_op = &sign_op;
  sign_op.result = &signed_result;
  signed_result.signature.assign(256, 0x5A);
  HRESULT hr = E_FAIL;
  int failure = -100;
  std::vector<uint8_t> out;
  std::vector<uint8_t> challenge(32);
  for (size_t i = 0; i < challenge.size(); i++) challenge[i] = static_cast<uint8_t>(0xA5 ^ i);

  Fresh(&manager, &buffers);
  g_owner = nullptr;
  hk::Operation* started = hk::StartSign(77, kName, kNameLength, challenge.data(),
                                         challenge.size(), &failure, &hr);
  Check(started == nullptr && failure == hk::kNotForeground && manager.calls == 0 &&
            credential.sign_calls == 0,
        "a sign for an app that is not in front does not start or open anything");

  Fresh(&manager, &buffers);
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  Check(started != nullptr && failure == hk::kSuccess, "a sign starts");
  Check(manager.last_name == kName && credential.signed_data == challenge,
        "on the named credential, over exactly the data given");
  Check(credential.refs == 2, "the credential is held while its sign runs");
  int r = hk::Await(started, &out, &hr);
  Check(r == hk::kSuccess && hr == S_OK && out == signed_result.signature,
        "a sign reports Windows' signature");
  hk::Release(started);
  Check(sign_op.closes == 1 && sign_op.refs == 1 && credential.refs == 1 &&
            signed_result.refs == 1,
        "Release closes the sign and drops every reference");

  for (int status : {hk::kUserCanceled, hk::kNotFound, hk::kSecurityDeviceLocked,
                     hk::kUserPrefersPassword, hk::kUnknownError}) {
    signed_result.status = status;
    started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure,
                            &hr);
    r = hk::Await(started, &out, &hr);
    Check(r == status && out.empty(), "a sign's KeyCredentialStatus is reported as itself");
    hk::Release(started);
  }
  signed_result.status = 99;
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  r = hk::Await(started, &out, &hr);
  Check(r == hk::kFailed && hr == E_UNEXPECTED, "a sign's unknown status is a failure");
  hk::Release(started);
  signed_result.status = hk::kSuccess;

  signed_result.signature.clear();
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  r = hk::Await(started, &out, &hr);
  Check(r == hk::kFailed && hr == E_UNEXPECTED && out.empty(), "an empty signature is a failure");
  hk::Release(started);
  signed_result.signature.assign(256, 0x5A);
  signed_result.result_hr = E_POINTER;
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  r = hk::Await(started, &out, &hr);
  Check(r == hk::kFailed && hr == E_POINTER && out.empty(),
        "a signature that cannot be read is a failure");
  hk::Release(started);
  signed_result.result_hr = S_OK;

  opened.status = hk::kNotFound;
  int signs = credential.sign_calls;
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  Check(started == nullptr && failure == hk::kNotFound && credential.sign_calls == signs,
        "a credential that is gone (Windows Hello reset) is NotFound, with no dialog");
  opened.status = hk::kSuccess;

  credential.sign_hr = NTE_BAD_KEYSET;
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  Check(started == nullptr && failure == hk::kFailed && hr == NTE_BAD_KEYSET,
        "RequestSignAsync refused is reported");
  credential.sign_hr = S_OK;
  buffers.create_hr = E_OUTOFMEMORY;
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), challenge.size(), &failure, &hr);
  Check(started == nullptr && failure == hk::kFailed && hr == E_OUTOFMEMORY,
        "a buffer that cannot be made is reported");
  buffers.create_hr = S_OK;

  signs = credential.sign_calls;
  started = hk::StartSign(77, kName, kNameLength, challenge.data(), 0, &failure, &hr);
  Check(started == nullptr && hr == E_INVALIDARG, "empty data is refused");
  std::vector<uint8_t> huge(hk::kMaxSignBytes + 1);
  started = hk::StartSign(77, kName, kNameLength, huge.data(), huge.size(), &failure, &hr);
  Check(started == nullptr && hr == E_INVALIDARG && credential.sign_calls == signs,
        "data over Gesher's limit is refused before any Windows call");

  Check(manager.refs == 1 && buffers.refs == 1 && open_op.refs == 1 && sign_op.refs == 1 &&
            credential.refs == 1 && opened.refs == 1 && signed_result.refs == 1 &&
            live_buffers == 0,
        "sign's references are all released");
}

void PromptContracts() {
  FakeManager manager;
  FakeBuffers buffers;
  FakeCredential credential;
  FakeRetrievalResult result;
  RetrievalAsync op;
  result.credential = &credential;
  op.result = &result;
  manager.create_op = &op;
  HRESULT hr = E_FAIL;
  int failure = -100;
  ULONGLONG elapsed = 0;

  {  // The dialog shows: brought in front of the owner once.
    Fresh(&manager, &buffers);
    g_owner = FakeWindow(0x4560);
    op.status = abi::kAsyncStarted;
    Waiter w;
    w.op = hk::StartCreate(31, kName, kNameLength, false, &failure, &hr);
    StartWaiter(&w);
    Sleep(100);
    g_prompt = FakeWindow(0x7890);
    Sleep(600);
    op.status = abi::kAsyncCompleted;
    bool done = Returned(&w, 3000, &elapsed);
    Check(done && w.result == hk::kSuccess, "a create that completes while awaited succeeds");
    Check(done && w.apartment_hr == S_OK && w.type == APTTYPE_MTA &&
              w.qualifier != APTTYPEQUALIFIER_IMPLICIT_MTA,
          "the awaiting thread joined the WinRT apartment itself");
    Check(g_front_calls == 1 && g_front_prompt == FakeWindow(0x7890) &&
              g_front_owner == FakeWindow(0x4560) && g_front_pid == 31,
          "Windows Hello's dialog is brought in front of the owner once");
    if (done) hk::Release(w.op);
  }

  {  // Bringing it in front fails (the user moved on): retried, but not on every poll.
    Fresh(&manager, &buffers);
    g_front_result = false;
    g_prompt = FakeWindow(0x7890);
    op.status = abi::kAsyncStarted;
    Waiter w;
    w.op = hk::StartCreate(31, kName, kNameLength, false, &failure, &hr);
    StartWaiter(&w);
    Sleep(900);
    int tries = g_front_calls;
    op.status = abi::kAsyncCompleted;
    bool done = Returned(&w, 3000, &elapsed);
    Check(done && tries >= 2 && tries <= 5,
          "a dialog that cannot be put in front is retried every quarter second");
    if (done) hk::Release(w.op);
  }

  {  // Windows honors the cancel, a little later.
    Fresh(&manager, &buffers);
    op.status = abi::kAsyncStarted;
    op.on_cancel = RetrievalAsync::OnCancel::kComplete;
    op.cancel_delay_ms = 150;
    Waiter w;
    w.op = hk::StartCreate(31, kName, kNameLength, false, &failure, &hr);
    int read_before = op.results_read;
    StartWaiter(&w);
    Sleep(50);
    hk::Cancel(w.op);
    hk::Cancel(w.op);
    bool done = Returned(&w, 3000, &elapsed);
    Check(done && w.result == hk::kCanceled && w.out.empty(), "a cancel Windows honors ends Canceled");
    Check(done && elapsed < 2000, "well inside the grace period");
    Check(op.cancels == 1 && op.results_read == read_before,
          "Cancel reaches Windows once, and a canceled result is never read");
    if (done) hk::Release(w.op);
  }

  for (RetrievalAsync::OnCancel mode :
       {RetrievalAsync::OnCancel::kFail, RetrievalAsync::OnCancel::kIgnore}) {
    bool fails = mode == RetrievalAsync::OnCancel::kFail;
    Fresh(&manager, &buffers);
    RetrievalAsync stuck;
    stuck.status = abi::kAsyncStarted;
    stuck.on_cancel = mode;
    stuck.result = &result;
    manager.create_op = &stuck;
    Waiter w;
    w.grace = 300;
    w.op = hk::StartCreate(31, kName, kNameLength, false, &failure, &hr);
    StartWaiter(&w);
    Sleep(50);
    hk::Cancel(w.op);
    bool done = Returned(&w, 3000, &elapsed);
    Check(done && w.result == hk::kCanceled,
          fails ? "a cancel Windows refuses still ends the wait, Canceled"
                : "a cancel Windows ignores still ends the wait, Canceled");
    Check(done && elapsed >= 300, "only after the grace period");
    manager.create_op = &op;
    if (!done) continue;  // the waiter owns the operation forever: the defect under test
    // Windows finishes the abandoned dialog later, as created: nobody may read that.
    stuck.status = abi::kAsyncCompleted;
    hk::Release(w.op);
    Check(stuck.results_read == 0 && stuck.closes == 0,
          "an abandoned operation is neither read nor closed");
    Check(stuck.refs == 1, "and its references are released");
  }

  Check(manager.refs == 1 && buffers.refs == 1 && op.refs == 1 && credential.refs == 1 &&
            result.refs == 1,
        "the prompt cases' references are all released");
}

}  // namespace

int main() {
  RealWindowsContracts();
  UseFakes();
  SupportedContracts();
  OpenContracts();
  DeleteContracts();
  CreateContracts();
  SignContracts();
  PromptContracts();
  hk::internal::SetBoundary(hk::internal::WindowsBoundary());

  printf("%d checks, %d failures\n", checks, failures);
  fflush(stdout);
  // A waiter the defect left blocked must not keep the process alive.
  ExitProcess(failures == 0 ? 0 : 1);
}
