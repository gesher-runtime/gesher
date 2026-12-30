// Window-thread TSF manager/document ownership. The Java/ART boundary only
// supplies portable snapshots and consumes edit transactions.
#pragma once
#include "text_store.h"
#include <memory>
namespace gesher::input {
class TextService {
 public:
  // On failure, *result is the failed call's HRESULT and *step (when given)
  // names that call, for the log (issue #915: isolated apps).
  static std::shared_ptr<TextService> Attach(HWND window, TextDocument initial,
      TextStore::Emit emit, TextStore::Schedule schedule, HRESULT* result,
      const char** step = nullptr);
  ~TextService();
  // Restore this owner's HWND association before another editor is attached.
  // Active COM calls retain the disconnected context until their lease ends.
  void Retire();
  void Update(TextDocument document);
  void Caret(const RECT& screen);
  void Geometry(TextGeometry geometry);
  void Pump();
  bool Key(UINT message, WPARAM key, LPARAM flags);
  void Focus(bool focused);
  // Only called by the explicit native fixture entry point. The COM DLL is
  // retained until the thread manager is deactivated, after all its callbacks.
  HRESULT RunTestService(const wchar_t* path);
 private:
  friend struct TextServiceProbeAccess;
  TextService() = default;
  HWND window_ = nullptr;
  ITfThreadMgr* manager_ = nullptr;
  ITfDocumentMgr* document_ = nullptr;
  ITfDocumentMgr* previous_ = nullptr;
  ITfContext* context_ = nullptr;
  ITfKeystrokeMgr* keys_ = nullptr;
  TextStore* store_ = nullptr;
  TfClientId client_ = 0;
  bool activated_ = false, associated_ = false, retired_ = false;
  HMODULE test_service_ = nullptr;
};
}  // namespace gesher::input
