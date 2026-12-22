// Copyright (C) 2026 The Gesher Authors
// SPDX-License-Identifier: Apache-2.0
// Gesher (devices track, ADR 0102 step 2): see hello_key_win.h.

#include "hello_key_win.h"

#include <stdio.h>

#include <atomic>
#include <mutex>

#include "hello_key_abi.h"
#include "hello_owner.h"
#include "hello_win.h"

namespace gesher::devices::hello_key {

using namespace abi;
using winrt::IAsyncInfo;

namespace {

// Windows Hello's dialog for KeyCredentialManager (Chromium's
// crypto/user_verifying_key_win.cc and KeePassXC look for the same class).
constexpr wchar_t kPromptClass[] = L"Credential Dialog Xaml Host";
// How often Await tries to bring the dialog in front while it may.
constexpr ULONGLONG kFrontRetryMs = 250;

void Log(const char* call, HRESULT hr) {
  fprintf(stderr, "gesher hello-key: %s failed: 0x%08lx\n", call, static_cast<unsigned long>(hr));
}

// FindWindowW matches any visible "Credential Dialog Xaml Host", also one that
// another process asked for. That is bounded as in Chromium: it is only brought
// in front while the requesting app is itself the foreground window, and only
// for the first kFrontWindowMs after the start.
HWND WindowsPromptWindow() {
  HWND window = FindWindowW(kPromptClass, nullptr);
  return window != nullptr && IsWindowVisible(window) ? window : nullptr;
}

bool WindowsBringToFront(HWND prompt, HWND owner, DWORD pid) {
  HWND foreground = GetForegroundWindow();
  if (foreground == prompt) return true;
  // Only over the app that asked: when the user has moved to another window
  // the dialog is not pushed in front of it.
  if (hello::RelationOf(owner, pid, foreground) != hello::Relation::kOwner) return false;
  // The app's window allows this on the user's input (gesher_window.cc).
  return SetForegroundWindow(prompt) != FALSE || GetForegroundWindow() == prompt;
}

std::mutex boundary_lock;
internal::Boundary boundary = internal::WindowsBoundary();

internal::Boundary Current() {
  std::lock_guard<std::mutex> guard(boundary_lock);
  return boundary;
}

// KeyCredentialStatus as a Result; a value this code does not know is a failure.
int MapStatus(int status, const char* call, HRESULT* hr) {
  if (status >= kSuccess && status <= kSecurityDeviceLocked) return status;
  fprintf(stderr, "gesher hello-key: %s answered an unknown KeyCredentialStatus %d\n", call,
          status);
  *hr = E_UNEXPECTED;
  return kFailed;
}

bool ValidName(const wchar_t* name, size_t length) {
  return name != nullptr && length > 0 && length <= kMaxNameLength;
}

// An HSTRING owned for one call.
class Name {
 public:
  Name(const wchar_t* s, size_t length) { hr_ = winrt::CreateString(s, length, &s_); }
  ~Name() { winrt::DeleteString(s_); }
  Name(const Name&) = delete;
  Name& operator=(const Name&) = delete;
  HRESULT hr() const { return hr_; }
  HSTRING get() const { return s_; }

 private:
  HSTRING s_ = nullptr;
  HRESULT hr_ = E_FAIL;
};

template <typename T>
HRESULT Factory(const internal::Boundary& b, const wchar_t* class_name, const IID& iid,
                T** out) {
  *out = nullptr;
  HRESULT hr = b.activation_factory(class_name, iid, reinterpret_cast<void**>(out));
  if (SUCCEEDED(hr) && *out == nullptr) hr = E_POINTER;
  return hr;
}

// The bytes of an IBuffer.
HRESULT Bytes(ICryptographicBufferStatics* buffers, IBuffer* buffer, std::vector<uint8_t>* out) {
  out->clear();
  if (buffer == nullptr) return E_POINTER;
  UINT32 size = 0;
  BYTE* data = nullptr;
  HRESULT hr = buffers->CopyToByteArray(buffer, &size, &data);
  if (FAILED(hr)) return hr;
  if (size > 0 && data == nullptr) return E_POINTER;
  if (size > 0) out->assign(data, data + size);
  CoTaskMemFree(data);
  return S_OK;
}

// The credential's public key as an X.509 SubjectPublicKeyInfo. Never empty on S_OK.
HRESULT PublicKey(ICryptographicBufferStatics* buffers, IKeyCredential* credential,
                  std::vector<uint8_t>* out) {
  IBuffer* buffer = nullptr;
  HRESULT hr = credential->RetrievePublicKeyWithBlobType(kX509SubjectPublicKeyInfo, &buffer);
  if (SUCCEEDED(hr)) hr = Bytes(buffers, buffer, out);
  winrt::Release(buffer);
  if (SUCCEEDED(hr) && out->empty()) hr = E_UNEXPECTED;
  if (FAILED(hr)) out->clear();
  return hr;
}

// Reads a finished retrieval: the Result, and on kSuccess the credential.
int RetrievalOutcome(RetrievalOperation* op, const char* call, IKeyCredential** credential,
                     HRESULT* hr) {
  *credential = nullptr;
  IKeyCredentialRetrievalResult* result = nullptr;
  HRESULT r = op->GetResults(&result);
  if (SUCCEEDED(r) && result == nullptr) r = E_POINTER;
  int status = -1;
  if (SUCCEEDED(r)) r = result->get_Status(&status);
  if (FAILED(r)) {
    winrt::Release(result);
    Log(call, r);
    *hr = r;
    return kFailed;
  }
  int outcome = MapStatus(status, call, hr);
  if (outcome == kSuccess) {
    r = result->get_Credential(credential);
    if (SUCCEEDED(r) && *credential == nullptr) r = E_POINTER;
    if (FAILED(r)) {
      Log("IKeyCredentialRetrievalResult::get_Credential", r);
      *hr = r;
      outcome = kFailed;
    }
  }
  winrt::Release(result);
  return outcome;
}

// OpenAsync without UI, bounded by kQuietTimeoutMs.
int OpenCredential(IKeyCredentialManagerStatics* manager, HSTRING name,
                   IKeyCredential** credential, HRESULT* hr) {
  *credential = nullptr;
  RetrievalOperation* op = nullptr;
  HRESULT r = manager->OpenAsync(name, &op);
  if (SUCCEEDED(r) && op == nullptr) r = E_POINTER;
  if (SUCCEEDED(r)) r = winrt::Wait(op, kQuietTimeoutMs);
  if (FAILED(r)) {
    winrt::Release(op);
    Log("OpenAsync", r);
    *hr = r;
    return kFailed;
  }
  int outcome = RetrievalOutcome(op, "OpenAsync", credential, hr);
  winrt::Release(op);
  return outcome;
}

}  // namespace

enum class Kind { kCreate, kSign };

struct Operation {
  Kind kind = Kind::kCreate;
  // The typed IAsyncOperation (RetrievalOperation or SignOperation).
  IUnknown* operation = nullptr;
  IAsyncInfo* info = nullptr;
  IKeyCredential* credential = nullptr;  // a sign's credential, held until Release
  ICryptographicBufferStatics* buffers = nullptr;
  internal::Boundary boundary{};
  HWND owner = nullptr;
  DWORD pid = 0;
  ULONGLONG started = 0;
  std::mutex lock;
  // GetTickCount64 at the first Cancel (never 0 once requested).
  std::atomic<ULONGLONG> cancel_tick{0};
  // Await gave up on an operation Windows did not end after Cancel.
  std::atomic<bool> abandoned{false};
  bool released = false;
};

namespace internal {

Boundary WindowsBoundary() {
  Boundary b{};
  b.activation_factory = winrt::GetActivationFactory;
  b.owner_window = hello::OwnerWindow;
  b.prompt_window = WindowsPromptWindow;
  b.bring_to_front = WindowsBringToFront;
  return b;
}

Boundary CurrentBoundary() {
  return Current();
}

void SetBoundary(const Boundary& replacement) {
  std::lock_guard<std::mutex> guard(boundary_lock);
  boundary = replacement;
}

}  // namespace internal

int Supported(HRESULT* hr) {
  *hr = S_OK;
  internal::Boundary b = Current();
  IKeyCredentialManagerStatics* manager = nullptr;
  HRESULT r = Factory(b, kKeyCredentialManager, IID_IKeyCredentialManagerStatics, &manager);
  if (FAILED(r)) {
    Log("GetActivationFactory(KeyCredentialManager)", r);
    *hr = r;
    return -1;
  }
  IAsyncOperation<boolean>* op = nullptr;
  r = manager->IsSupportedAsync(&op);
  winrt::Release(manager);
  if (SUCCEEDED(r) && op == nullptr) r = E_POINTER;
  if (SUCCEEDED(r)) r = winrt::Wait(op, kQuietTimeoutMs);
  boolean supported = 0;
  if (SUCCEEDED(r)) r = op->GetResults(&supported);
  winrt::Release(op);
  if (FAILED(r)) {
    Log("IsSupportedAsync", r);
    *hr = r;
    return -1;
  }
  return supported != 0 ? 1 : 0;
}

int Open(const wchar_t* name, size_t length, std::vector<uint8_t>* spki, HRESULT* hr) {
  *hr = S_OK;
  spki->clear();
  if (!ValidName(name, length)) {
    *hr = E_INVALIDARG;
    return kFailed;
  }
  internal::Boundary b = Current();
  IKeyCredentialManagerStatics* manager = nullptr;
  ICryptographicBufferStatics* buffers = nullptr;
  HRESULT r = Factory(b, kKeyCredentialManager, IID_IKeyCredentialManagerStatics, &manager);
  if (SUCCEEDED(r)) r = Factory(b, kCryptographicBuffer, IID_ICryptographicBufferStatics, &buffers);
  Name text(name, length);
  if (SUCCEEDED(r)) r = text.hr();
  if (FAILED(r)) {
    Log("Open setup", r);
    winrt::Release(manager);
    winrt::Release(buffers);
    *hr = r;
    return kFailed;
  }
  IKeyCredential* credential = nullptr;
  int outcome = OpenCredential(manager, text.get(), &credential, hr);
  if (outcome == kSuccess) {
    r = PublicKey(buffers, credential, spki);
    if (FAILED(r)) {
      Log("RetrievePublicKey", r);
      *hr = r;
      outcome = kFailed;
    }
  }
  winrt::Release(credential);
  winrt::Release(manager);
  winrt::Release(buffers);
  return outcome;
}

int Delete(const wchar_t* name, size_t length, HRESULT* hr) {
  *hr = S_OK;
  if (!ValidName(name, length)) {
    *hr = E_INVALIDARG;
    return kFailed;
  }
  internal::Boundary b = Current();
  IKeyCredentialManagerStatics* manager = nullptr;
  HRESULT r = Factory(b, kKeyCredentialManager, IID_IKeyCredentialManagerStatics, &manager);
  Name text(name, length);
  if (SUCCEEDED(r)) r = text.hr();
  IUnknown* action = nullptr;
  if (SUCCEEDED(r)) r = manager->DeleteAsync(text.get(), &action);
  if (SUCCEEDED(r) && action == nullptr) r = E_POINTER;
  if (SUCCEEDED(r)) r = winrt::Wait(action, kQuietTimeoutMs);
  winrt::Release(action);
  winrt::Release(manager);
  if (FAILED(r)) {
    Log("DeleteAsync", r);
    *hr = r;
    return kFailed;
  }
  return kSuccess;
}

namespace {

// The common start of a create and a sign: the owner, the factories and the
// name. On failure *failure and *hr are set and nothing is held.
bool Begin(DWORD pid, const wchar_t* name, size_t length, internal::Boundary* b, HWND* owner,
           IKeyCredentialManagerStatics** manager, ICryptographicBufferStatics** buffers,
           int* failure, HRESULT* hr) {
  *failure = kSuccess;
  *hr = S_OK;
  if (!ValidName(name, length)) {
    *failure = kFailed;
    *hr = E_INVALIDARG;
    return false;
  }
  HRESULT r = winrt::EnsureApartment();
  if (FAILED(r)) {
    Log("RoInitialize", r);
    *failure = kFailed;
    *hr = r;
    return false;
  }
  *b = Current();
  // Before any Windows call: no dialog for an app that is not in front.
  *owner = b->owner_window(pid);
  if (*owner == nullptr) {
    *failure = kNotForeground;
    return false;
  }
  r = Factory(*b, kKeyCredentialManager, IID_IKeyCredentialManagerStatics, manager);
  if (SUCCEEDED(r)) r = Factory(*b, kCryptographicBuffer, IID_ICryptographicBufferStatics, buffers);
  if (FAILED(r)) {
    Log("GetActivationFactory", r);
    winrt::Release(*manager);
    winrt::Release(*buffers);
    *failure = kFailed;
    *hr = r;
    return false;
  }
  return true;
}

// Takes ownership of `typed`, `credential` and `buffers` (released on failure).
template <typename T>
Operation* Wrap(Kind kind, T* typed, IKeyCredential* credential,
                ICryptographicBufferStatics* buffers, const internal::Boundary& b, HWND owner,
                DWORD pid, int* failure, HRESULT* hr) {
  IAsyncInfo* info = nullptr;
  HRESULT r = typed->QueryInterface(winrt::IID_IAsyncInfo, reinterpret_cast<void**>(&info));
  if (SUCCEEDED(r) && info == nullptr) r = E_POINTER;
  if (FAILED(r)) {
    Log("IAsyncOperation::QueryInterface(IAsyncInfo)", r);
    // Without IAsyncInfo the operation can be neither awaited nor canceled;
    // Windows ends its dialog itself and nobody reads the result.
    winrt::Release(typed);
    winrt::Release(credential);
    winrt::Release(buffers);
    *failure = kFailed;
    *hr = r;
    return nullptr;
  }
  Operation* op = new Operation;
  op->kind = kind;
  op->operation = typed;
  op->info = info;
  op->credential = credential;
  op->buffers = buffers;
  op->boundary = b;
  op->owner = owner;
  op->pid = pid;
  op->started = GetTickCount64();
  return op;
}

}  // namespace

Operation* StartCreate(DWORD pid, const wchar_t* name, size_t length, bool replace, int* failure,
                       HRESULT* hr) {
  internal::Boundary b{};
  HWND owner = nullptr;
  IKeyCredentialManagerStatics* manager = nullptr;
  ICryptographicBufferStatics* buffers = nullptr;
  if (!Begin(pid, name, length, &b, &owner, &manager, &buffers, failure, hr)) return nullptr;
  Name text(name, length);
  HRESULT r = text.hr();
  RetrievalOperation* typed = nullptr;
  if (SUCCEEDED(r)) {
    r = manager->RequestCreateAsync(text.get(), replace ? kReplaceExisting : kFailIfExists,
                                    &typed);
  }
  if (SUCCEEDED(r) && typed == nullptr) r = E_POINTER;
  winrt::Release(manager);
  if (FAILED(r)) {
    Log("RequestCreateAsync", r);
    winrt::Release(typed);
    winrt::Release(buffers);
    *failure = kFailed;
    *hr = r;
    return nullptr;
  }
  return Wrap(Kind::kCreate, typed, nullptr, buffers, b, owner, pid, failure, hr);
}

Operation* StartSign(DWORD pid, const wchar_t* name, size_t name_length, const uint8_t* data,
                     size_t size, int* failure, HRESULT* hr) {
  if (data == nullptr || size == 0 || size > kMaxSignBytes) {
    *failure = kFailed;
    *hr = E_INVALIDARG;
    return nullptr;
  }
  internal::Boundary b{};
  HWND owner = nullptr;
  IKeyCredentialManagerStatics* manager = nullptr;
  ICryptographicBufferStatics* buffers = nullptr;
  if (!Begin(pid, name, name_length, &b, &owner, &manager, &buffers, failure, hr)) return nullptr;
  Name text(name, name_length);
  HRESULT r = text.hr();
  IKeyCredential* credential = nullptr;
  int opened = kFailed;
  if (SUCCEEDED(r)) {
    opened = OpenCredential(manager, text.get(), &credential, hr);
  } else {
    Log("WindowsCreateString", r);
    *hr = r;
  }
  winrt::Release(manager);
  if (opened != kSuccess) {
    winrt::Release(buffers);
    *failure = opened;
    return nullptr;
  }
  std::vector<BYTE> copy(data, data + size);
  IBuffer* buffer = nullptr;
  r = buffers->CreateFromByteArray(static_cast<UINT32>(copy.size()), copy.data(), &buffer);
  if (SUCCEEDED(r) && buffer == nullptr) r = E_POINTER;
  SignOperation* typed = nullptr;
  if (SUCCEEDED(r)) r = credential->RequestSignAsync(buffer, &typed);
  if (SUCCEEDED(r) && typed == nullptr) r = E_POINTER;
  winrt::Release(buffer);
  if (FAILED(r)) {
    Log("RequestSignAsync", r);
    winrt::Release(typed);
    winrt::Release(credential);
    winrt::Release(buffers);
    *failure = kFailed;
    *hr = r;
    return nullptr;
  }
  return Wrap(Kind::kSign, typed, credential, buffers, b, owner, pid, failure, hr);
}

namespace {

int CreateOutcome(Operation* op, std::vector<uint8_t>* out, HRESULT* hr) {
  IKeyCredential* credential = nullptr;
  int outcome = RetrievalOutcome(static_cast<RetrievalOperation*>(op->operation),
                                 "RequestCreateAsync", &credential, hr);
  if (outcome == kSuccess) {
    HRESULT r = PublicKey(op->buffers, credential, out);
    if (FAILED(r)) {
      Log("RetrievePublicKey", r);
      *hr = r;
      outcome = kFailed;
    }
  }
  winrt::Release(credential);
  return outcome;
}

int SignOutcome(Operation* op, std::vector<uint8_t>* out, HRESULT* hr) {
  IKeyCredentialOperationResult* result = nullptr;
  HRESULT r = static_cast<SignOperation*>(op->operation)->GetResults(&result);
  if (SUCCEEDED(r) && result == nullptr) r = E_POINTER;
  int status = -1;
  if (SUCCEEDED(r)) r = result->get_Status(&status);
  if (FAILED(r)) {
    winrt::Release(result);
    Log("RequestSignAsync result", r);
    *hr = r;
    return kFailed;
  }
  int outcome = MapStatus(status, "RequestSignAsync", hr);
  if (outcome == kSuccess) {
    IBuffer* signature = nullptr;
    r = result->get_Result(&signature);
    if (SUCCEEDED(r)) r = Bytes(op->buffers, signature, out);
    winrt::Release(signature);
    if (SUCCEEDED(r) && out->empty()) r = E_UNEXPECTED;
    if (FAILED(r)) {
      Log("IKeyCredentialOperationResult::get_Result", r);
      out->clear();
      *hr = r;
      outcome = kFailed;
    }
  }
  winrt::Release(result);
  return outcome;
}

}  // namespace

int Await(Operation* op, std::vector<uint8_t>* out, HRESULT* hr, DWORD cancel_grace_ms) {
  out->clear();
  *hr = S_OK;
  // The awaiting thread is the Java backend's own daemon thread: it joins the
  // apartment itself.
  HRESULT r = winrt::EnsureApartment();
  if (FAILED(r)) Log("RoInitialize (await)", r);
  int status = kAsyncStarted;
  DWORD delay = 1;
  bool in_front = false;
  ULONGLONG front_tried = 0;
  while (SUCCEEDED(r = op->info->get_Status(&status)) && status == kAsyncStarted) {
    ULONGLONG now = GetTickCount64();
    ULONGLONG requested = op->cancel_tick.load();
    if (requested != 0 && now - requested >= cancel_grace_ms) {
      fprintf(stderr,
              "gesher hello-key: Windows did not end a canceled operation within %lu ms; "
              "abandoning it\n",
              static_cast<unsigned long>(cancel_grace_ms));
      op->abandoned.store(true);
      return kCanceled;
    }
    // Windows Hello's dialog opens without an owner: put it in front of the app
    // that asked, as soon as it shows, while the app is still in front.
    if (!in_front && requested == 0 && now - op->started < kFrontWindowMs &&
        (front_tried == 0 || now - front_tried >= kFrontRetryMs)) {
      HWND prompt = op->boundary.prompt_window();
      if (prompt != nullptr) {
        front_tried = now;
        in_front = op->boundary.bring_to_front(prompt, op->owner, op->pid);
      }
    }
    Sleep(delay);
    if (delay < 20) delay *= 2;
  }
  if (FAILED(r)) {
    Log("IAsyncInfo::get_Status", r);
    *hr = r;
    return kFailed;
  }
  if (status == kAsyncCanceled) return kCanceled;
  if (status != kAsyncCompleted) {
    HRESULT code = E_FAIL;
    op->info->get_ErrorCode(&code);
    if (SUCCEEDED(code)) code = E_FAIL;
    Log(op->kind == Kind::kCreate ? "RequestCreateAsync completion" : "RequestSignAsync completion",
        code);
    *hr = code;
    return kFailed;
  }
  return op->kind == Kind::kCreate ? CreateOutcome(op, out, hr) : SignOutcome(op, out, hr);
}

void Cancel(Operation* op) {
  HRESULT r = winrt::EnsureApartment();
  if (FAILED(r)) Log("RoInitialize (cancel)", r);
  std::lock_guard<std::mutex> guard(op->lock);
  if (op->released || op->cancel_tick.load() != 0) return;
  ULONGLONG now = GetTickCount64();
  op->cancel_tick.store(now != 0 ? now : 1);
  r = op->info->Cancel();
  if (FAILED(r)) Log("IAsyncInfo::Cancel", r);
}

void Release(Operation* op) {
  {
    std::lock_guard<std::mutex> guard(op->lock);
    op->released = true;
    // IAsyncInfo::Close is only legal on a finished operation; an abandoned one
    // still runs inside Windows and ends there.
    if (!op->abandoned.load()) op->info->Close();
    winrt::Release(op->info);
    winrt::Release(op->operation);
    winrt::Release(op->credential);
    winrt::Release(op->buffers);
  }
  delete op;
}

}  // namespace gesher::devices::hello_key
