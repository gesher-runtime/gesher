#include "text_service.h"
#include <objbase.h>
#include <utility>
namespace gesher::input {
std::shared_ptr<TextService> TextService::Attach(HWND window, TextDocument initial,
    TextStore::Emit emit, TextStore::Schedule schedule, HRESULT* result, const char** step) {
  auto service = std::shared_ptr<TextService>(new TextService());
  service->window_ = window;
  service->store_ = new TextStore(window, std::move(emit), std::move(schedule));
  service->store_->Update(std::move(initial));
  const char* failed = nullptr;
  auto setup = [&]() -> HRESULT {
    failed = "CoCreateInstance(CLSID_TF_ThreadMgr)";
    HRESULT status = CoCreateInstance(CLSID_TF_ThreadMgr, nullptr, CLSCTX_INPROC_SERVER,
        IID_ITfThreadMgr, reinterpret_cast<void**>(&service->manager_));
    if (FAILED(status)) return status;
    failed = "ITfThreadMgr::Activate";
    status = service->manager_->Activate(&service->client_);
    if (FAILED(status)) return status;
    service->activated_ = true;
    failed = "ITfThreadMgr::CreateDocumentMgr";
    status = service->manager_->CreateDocumentMgr(&service->document_);
    if (FAILED(status)) return status;
    TfEditCookie cookie = 0;
    failed = "ITfDocumentMgr::CreateContext";
    status = service->document_->CreateContext(service->client_, 0,
        static_cast<ITextStoreACP*>(service->store_), &service->context_, &cookie);
    if (FAILED(status)) return status;
    failed = "ITfDocumentMgr::Push";
    status = service->document_->Push(service->context_);
    if (FAILED(status)) return status;
    failed = "ITfThreadMgr::AssociateFocus";
    status = service->manager_->AssociateFocus(window, service->document_, &service->previous_);
    if (FAILED(status)) return status;
    failed = nullptr;
    service->associated_ = true;
    service->manager_->QueryInterface(IID_ITfKeystrokeMgr, reinterpret_cast<void**>(&service->keys_));
    if (GetFocus() == window) service->Focus(true);
    return S_OK;
  };
  HRESULT status = setup();
  if (result != nullptr) *result = status;
  if (step != nullptr) *step = FAILED(status) ? failed : nullptr;
  return SUCCEEDED(status) ? service : nullptr;
}
TextService::~TextService() {
  Retire();
  if (previous_ != nullptr) previous_->Release();
  if (document_ != nullptr) document_->Pop(TF_POPF_ALL);
  if (context_ != nullptr) context_->Release();
  if (document_ != nullptr) document_->Release();
  if (keys_ != nullptr) keys_->Release();
  if (activated_) manager_->Deactivate();
  if (manager_ != nullptr) manager_->Release();
  if (store_ != nullptr) store_->Release();
  if (test_service_ != nullptr) FreeLibrary(test_service_);
}
void TextService::Retire() {
  if (retired_) return;
  retired_ = true;
  if (store_ != nullptr) store_->Disconnect();
  if (associated_) {
    associated_ = false;
    ITfDocumentMgr* replaced = nullptr;
    manager_->AssociateFocus(window_, previous_, &replaced);
    if (replaced != nullptr) replaced->Release();
  }
}
void TextService::Update(TextDocument document) { if (!retired_) store_->Update(std::move(document)); }
void TextService::Caret(const RECT& screen) { if (!retired_) store_->Caret(screen); }
void TextService::Geometry(TextGeometry geometry) { if (!retired_) store_->Geometry(std::move(geometry)); }
void TextService::Pump() { if (!retired_) store_->Pump(); }
void TextService::Focus(bool focused) { if (!retired_ && manager_ != nullptr) manager_->SetFocus(focused ? document_ : nullptr); }
bool TextService::Key(UINT message, WPARAM key, LPARAM flags) {
  if (retired_ || keys_ == nullptr) return false;
  BOOL eaten = FALSE;
  if (message == WM_KEYDOWN || message == WM_SYSKEYDOWN) {
    if (FAILED(keys_->TestKeyDown(key, flags, &eaten)) || !eaten || retired_) return false;
    return SUCCEEDED(keys_->KeyDown(key, flags, &eaten)) && eaten;
  }
  if (message == WM_KEYUP || message == WM_SYSKEYUP) {
    if (FAILED(keys_->TestKeyUp(key, flags, &eaten)) || !eaten || retired_) return false;
    return SUCCEEDED(keys_->KeyUp(key, flags, &eaten)) && eaten;
  }
  return false;
}
HRESULT TextService::RunTestService(const wchar_t* path) {
  if (retired_) return E_UNEXPECTED;
  if (path == nullptr || *path == 0) return E_ACCESSDENIED;
  if (test_service_ == nullptr) {
    test_service_ = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (test_service_ == nullptr) return HRESULT_FROM_WIN32(GetLastError());
  }
  using Entry = HRESULT(WINAPI*)(ITfThreadMgr*, TfClientId);
  auto entry = reinterpret_cast<Entry>(reinterpret_cast<void*>(GetProcAddress(test_service_, "gesher_test_reconversion")));
  if (entry == nullptr) return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
  Focus(true);
  if (retired_) return E_UNEXPECTED;
  return entry(manager_, client_);
}
}  // namespace gesher::input
