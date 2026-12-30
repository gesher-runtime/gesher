// Copyright (C) 2026 The Gesher Authors.
// SPDX-License-Identifier: Apache-2.0
//
// The intent chooser's dialog (compat/windows/choice_dialog.h) for the
// desktop-user helper (compat/binder/filesystem_desktop_host.cc, kChoose). The
// helper has validated the text (desktop_choice_wire.h); the dialog checks its
// own bounds again.

#ifdef NOGDI
#undef NOGDI
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "devsvc_win32.h"
#include "../windows/choice_dialog.h"

namespace gesher {
namespace devsvc {

namespace {

struct Lifetime {
  bool (*active)(void*);
  void* context;
};

BOOL ChoiceActive(void* value) {
  const auto* lifetime = static_cast<const Lifetime*>(value);
  return lifetime->active(lifetime->context) ? TRUE : FALSE;
}

}  // namespace

ChoiceAnswer ShowChoice(const std::wstring& requester, const std::wstring& title,
    const std::vector<std::wstring>& labels, const std::vector<bool>& selectable,
    uint32_t owner_pid, bool (*active)(void*), void* context) {
  ChoiceAnswer answer;
  if (!active || labels.size() != selectable.size() ||
      labels.size() > static_cast<size_t>(GESHER_CHOICE_MAX_LABELS)) {
    answer.row = GESHER_CHOICE_CANCEL;
    return answer;
  }
  std::vector<const WCHAR*> rows;
  std::vector<BOOL> enabled;
  for (size_t i = 0; i < labels.size(); ++i) {
    rows.push_back(labels[i].c_str());
    enabled.push_back(selectable[i] ? TRUE : FALSE);
  }
  Lifetime lifetime{active, context};
  GesherChoiceRequest request;
  ZeroMemory(&request, sizeof(request));
  request.package_name = requester.c_str();
  request.prompt = title.c_str();
  request.labels = rows.data();
  request.selectable = enabled.data();
  request.count = static_cast<int>(rows.size());
  request.intent_choice = TRUE;
  request.owner_pid = owner_pid;
  request.active = ChoiceActive;
  request.context = &lifetime;
  GesherChoiceFailure failure;
  answer.row = GesherChoiceDialogShow(&request, &failure);
  answer.failed = failure.failed != FALSE;
  answer.error = failure.error;
  return answer;
}

}  // namespace devsvc
}  // namespace gesher
