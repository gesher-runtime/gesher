/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
/*
 * Gesher's choice dialog: a list of rows to choose one from, with Select and
 * Cancel (and, for accounts, Add account). The system server shows it through
 * JNI (compat/credentials/account_chooser.inc: AccountChooser, IntentChooser);
 * on the installed device, whose system server runs in an AppContainer under
 * the runtime identity and cannot show a window to the user, the desktop-user
 * helper shows it instead (compat/binder/filesystem_desktop_host.cc, kChoose).
 *
 * No JNI here: the caller owns and validates the text, and the dialog asks the
 * caller's lifetime predicate on its own thread. Shared by C (system-server JNI)
 * and C++ (the desktop-user helper).
 */
#ifndef GESHER_CHOICE_DIALOG_H
#define GESHER_CHOICE_DIALOG_H

#include <windows.h>
#include <wchar.h>
#include "../locale/ui_locale.h"
#include "dialog_owner.h"
#include "host_dialog_theme.h"
#include "nonclient_rtl.h"

enum {
  GESHER_CHOICE_MAX_LABELS = 256,
  GESHER_CHOICE_MAX_ACCOUNT_LABELS = 64,
  GESHER_CHOICE_MAX_LABEL_CHARS = 2048,
  GESHER_CHOICE_MAX_PACKAGE_CHARS = 1024,
  /* Results other than a row. */
  GESHER_CHOICE_CANCEL = -1,
  GESHER_CHOICE_ADD = -2,
  GESHER_CHOICE_UNAVAILABLE = -3,
  /* Control IDs (tests/native/account_chooser_test.c finds the rows by them). */
  GESHER_CHOICE_LIST = 1001,
  GESHER_CHOICE_ADD_BUTTON = 1002,
  GESHER_CHOICE_BRAND = 1003,
  GESHER_CHOICE_PROMPT = 1004,
  GESHER_CHOICE_TIMER = 1,
  GESHER_CHOICE_WIDTH = 320 /* dialog units */
};

/* Whether the request is still wanted; called on the dialog's own thread. */
typedef BOOL (*GesherChoiceActive)(void* context);

typedef struct {
  const WCHAR* package_name;  /* Who asks, shown left to right. */
  const WCHAR* prompt;        /* NULL: the account prompt. */
  const WCHAR* const* labels;
  const BOOL* selectable;     /* NULL: every row. */
  int count;
  BOOL can_add;               /* Account choice: offer Add account. */
  BOOL intent_choice;         /* The intent chooser's title, and UNAVAILABLE when no dialog opens. */
  DWORD owner_pid;            /* The app whose window owns the dialog, or 0. */
  GesherChoiceActive active;
  void* context;
} GesherChoiceRequest;

/* Why no dialog opened: DialogBoxIndirectParamW failed, with its GetLastError(). */
typedef struct {
  BOOL failed;
  DWORD error;
} GesherChoiceFailure;

typedef struct {
  const GesherChoiceRequest* request;
  DWORD thread;
  enum GesherUiLanguage language;
  BOOL ended;
  BOOL created;
  HFONT heading_font;
  HFONT brand_font;
  GesherHostTheme theme;
  int result;
} GesherChoiceState;

static inline BOOL GesherChoiceTextValid(const WCHAR* text, size_t maximum) {
  if (text == NULL) return FALSE;
  size_t length = wcsnlen(text, maximum + 1);
  return length > 0 && length <= maximum;
}

/* The modal dialog pumps the caller's thread: the predicate never runs on
 * another thread (a JNI predicate's environment is that thread's). */
static inline BOOL GesherChoiceActiveNow(GesherChoiceState* state) {
  if (GetCurrentThreadId() != state->thread) return FALSE;
  return state->request->active(state->request->context);
}

static inline void GesherChoiceFinish(HWND dialog, GesherChoiceState* state, int result) {
  if (state->ended) return;
  state->ended = TRUE;
  state->result = result;
  KillTimer(dialog, GESHER_CHOICE_TIMER);
  HWND list = GetDlgItem(dialog, GESHER_CHOICE_LIST);
  if (list != NULL) SendMessageW(list, LB_RESETCONTENT, 0, 0);
  EndDialog(dialog, result);
}

static inline HWND GesherChoiceControl(HWND dialog, DWORD extra, const WCHAR* klass,
        const WCHAR* text, DWORD style, int id, int x, int y, int width, int height) {
  RECT bounds = {x, y, x + width, y + height};
  if (!MapDialogRect(dialog, &bounds)) return NULL;
  HWND control = CreateWindowExW(extra, klass, text, WS_CHILD | WS_VISIBLE | style,
      bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
      dialog, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
  if (control != NULL) {
    SendMessageW(control, WM_SETFONT, SendMessageW(dialog, WM_GETFONT, 0, 0), FALSE);
  }
  return control;
}

/* A right-to-left layout keeps each control's size and moves it to the other side. */
static inline int GesherChoiceX(BOOL rtl_layout, int x, int width) {
  return rtl_layout ? GESHER_CHOICE_WIDTH - x - width : x;
}

static inline BOOL GesherChoiceCreateControls(HWND dialog, GesherChoiceState* state) {
  const GesherChoiceRequest* request = state->request;
  GesherHostThemeInit(&state->theme, dialog);
  BOOL rtl = GesherUiRtl(state->language);
  BOOL rtl_layout = rtl || GesherDesktopRtl();
  if (rtl_layout) GesherSetNonclientRtl(dialog, TRUE);
  DWORD reading = rtl ? WS_EX_RTLREADING : 0;
  DWORD alignment = rtl ? SS_RIGHT : SS_LEFT;
  HWND brand = GesherChoiceControl(dialog, reading, L"STATIC",
      GesherUiText(state->language, "brand"), alignment,
      GESHER_CHOICE_BRAND, 16, 10, 288, 14);
  HWND prompt = GesherChoiceControl(dialog, reading, L"STATIC",
      request->prompt != NULL ? request->prompt
                              : GesherUiText(state->language, "chooser_prompt"),
      // Wraps to the two lines the heading font fits; ellipsis only after that.
      alignment | SS_EDITCONTROL | SS_ENDELLIPSIS | SS_NOPREFIX, GESHER_CHOICE_PROMPT,
      16, 30, 288, 26);
  // A package identifier remains LTR even when the host UI uses Hebrew.
  HWND package = GesherChoiceControl(dialog, WS_EX_LTRREADING, L"STATIC",
      request->package_name, SS_LEFT | SS_ENDELLIPSIS, -1, 16, 58, 288, 18);
  HWND list = GesherChoiceControl(dialog, reading | (rtl ? WS_EX_RIGHT : 0), L"LISTBOX", L"",
      WS_TABSTOP | WS_BORDER | WS_VSCROLL | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT,
      GESHER_CHOICE_LIST, 16, 82, 288, 126);
  HWND select = GesherChoiceControl(dialog, 0, L"BUTTON",
      GesherUiText(state->language, "chooser_select"),
      WS_TABSTOP | BS_OWNERDRAW, IDOK, GesherChoiceX(rtl_layout, 140, 80), 218, 80, 22);
  HWND cancel = GesherChoiceControl(dialog, 0, L"BUTTON",
      GesherUiText(state->language, "chooser_cancel"),
      WS_TABSTOP | BS_OWNERDRAW, IDCANCEL, GesherChoiceX(rtl_layout, 228, 76), 218, 76, 22);
  HWND add = request->can_add ? GesherChoiceControl(dialog, 0, L"BUTTON",
      GesherUiText(state->language, "chooser_add"),
      WS_TABSTOP | BS_OWNERDRAW, GESHER_CHOICE_ADD_BUTTON,
      GesherChoiceX(rtl_layout, 16, 114), 218, 114, 22) : NULL;
  if (!brand || !prompt || !package || !list || !select || !cancel
      || (request->can_add && !add)) {
    return FALSE;
  }
  GesherHostSetFont(prompt, &state->heading_font, 145, FW_SEMIBOLD);
  GesherHostSetFont(brand, &state->brand_font, 100, FW_BOLD);
  return TRUE;
}

static inline BOOL GesherChoiceSelectable(const GesherChoiceState* state, LRESULT row) {
  const GesherChoiceRequest* request = state->request;
  return row >= 0 && row < request->count
      && (request->selectable == NULL || request->selectable[row]);
}

/* Windows invokes this procedure with its host CALLBACK ABI. */
static inline INT_PTR CALLBACK GesherChoiceDialogProc(HWND dialog, UINT message,
        WPARAM wparam, LPARAM lparam) {
  GesherChoiceState* state = (GesherChoiceState*)GetWindowLongPtrW(dialog, DWLP_USER);
  if (message == WM_INITDIALOG) {
    state = (GesherChoiceState*)lparam;
    SetLastError(0);
    LONG_PTR previous = SetWindowLongPtrW(dialog, DWLP_USER, (LONG_PTR)state);
    if ((previous == 0 && GetLastError() != 0) || !GesherChoiceActiveNow(state)) {
      GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
      return FALSE;
    }
    state->created = TRUE;
    if (!GesherChoiceCreateControls(dialog, state)) {
      GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
      return FALSE;
    }
    HWND list = GetDlgItem(dialog, GESHER_CHOICE_LIST);
    HWND select = GetDlgItem(dialog, IDOK);
    HWND cancel = GetDlgItem(dialog, IDCANCEL);
    for (int i = 0; i < state->request->count; ++i) {
      LRESULT added = SendMessageW(list, LB_ADDSTRING, 0, (LPARAM)state->request->labels[i]);
      if (added == LB_ERR || added == LB_ERRSPACE) {
        GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
        return FALSE;
      }
    }
    SendMessageW(list, LB_SETCURSEL, (WPARAM)-1, 0);
    EnableWindow(select, FALSE);
    SendMessageW(dialog, DM_SETDEFID, IDCANCEL, 0);
    if (SetTimer(dialog, GESHER_CHOICE_TIMER, 250, NULL) == 0) {
      GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
      return FALSE;
    }
    /* The system server and the desktop helper run in the background, and
     * Windows may refuse them the foreground: a dialog that cannot be raised
     * flashes on the taskbar instead. */
    if (!SetForegroundWindow(dialog)) {
      FLASHWINFO flash = {sizeof(flash), dialog, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
      FlashWindowEx(&flash);
    }
    SetFocus(cancel);
    return FALSE;
  }
  if (state == NULL) return FALSE;
  if (message == WM_TIMER && wparam == GESHER_CHOICE_TIMER) {
    if (!GesherChoiceActiveNow(state)) GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
    return TRUE;
  }
  if (message == GESHER_HOST_REFONT) {
    GesherHostSetFont(GetDlgItem(dialog, GESHER_CHOICE_PROMPT), &state->heading_font,
                      145, FW_SEMIBOLD);
    GesherHostSetFont(GetDlgItem(dialog, GESHER_CHOICE_BRAND), &state->brand_font,
                      100, FW_BOLD);
    return TRUE;
  }
  if (message == WM_CLOSE) {
    GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
    return TRUE;
  }
  if (message == WM_DESTROY) {
    KillTimer(dialog, GESHER_CHOICE_TIMER);
    if (state->heading_font != NULL) DeleteObject(state->heading_font);
    if (state->brand_font != NULL) DeleteObject(state->brand_font);
    GesherHostThemeDispose(&state->theme);
    SetWindowLongPtrW(dialog, DWLP_USER, 0);
    return TRUE;
  }
  if (message != WM_COMMAND)
    return GesherHostThemeEvent(dialog, &state->theme, message, wparam, lparam,
                                GESHER_CHOICE_BRAND);
  int command = LOWORD(wparam);
  if (command == IDCANCEL) {
    GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
    return TRUE;
  }
  if (command == GESHER_CHOICE_LIST && HIWORD(wparam) == LBN_SELCHANGE) {
    if (!GesherChoiceActiveNow(state)) {
      GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
      return TRUE;
    }
    LRESULT selected = SendDlgItemMessageW(dialog, GESHER_CHOICE_LIST, LB_GETCURSEL, 0, 0);
    EnableWindow(GetDlgItem(dialog, IDOK), GesherChoiceSelectable(state, selected));
    return TRUE;
  }
  if (command == IDOK || command == GESHER_CHOICE_ADD_BUTTON) {
    if (!GesherChoiceActiveNow(state)) {
      GesherChoiceFinish(dialog, state, GESHER_CHOICE_CANCEL);
      return TRUE;
    }
    if (command == GESHER_CHOICE_ADD_BUTTON) {
      if (state->request->can_add) GesherChoiceFinish(dialog, state, GESHER_CHOICE_ADD);
    } else {
      if (!IsWindowEnabled(GetDlgItem(dialog, IDOK))) return TRUE;
      LRESULT selected = SendDlgItemMessageW(dialog, GESHER_CHOICE_LIST, LB_GETCURSEL, 0, 0);
      if (GesherChoiceSelectable(state, selected)) GesherChoiceFinish(dialog, state, (int)selected);
    }
    return TRUE;
  }
  return FALSE;
}

/*
 * Shows the dialog and waits for the user: the chosen row, GESHER_CHOICE_ADD,
 * GESHER_CHOICE_CANCEL (also when the request ends or the input is invalid), or,
 * for an intent choice whose dialog could not be created at all,
 * GESHER_CHOICE_UNAVAILABLE. *failure says whether DialogBoxIndirectParamW
 * failed (the dialog never opened) and its GetLastError().
 */
static inline int GesherChoiceDialogShow(const GesherChoiceRequest* request,
        GesherChoiceFailure* failure) {
  if (failure != NULL) ZeroMemory(failure, sizeof(*failure));
  int maximum = request != NULL && request->intent_choice ? GESHER_CHOICE_MAX_LABELS
                                                          : GESHER_CHOICE_MAX_ACCOUNT_LABELS;
  if (request == NULL || request->active == NULL || request->count < 0
      || request->count > maximum || (request->count > 0 && request->labels == NULL)
      || !GesherChoiceTextValid(request->package_name, GESHER_CHOICE_MAX_PACKAGE_CHARS)
      || (request->prompt != NULL
          && !GesherChoiceTextValid(request->prompt, GESHER_CHOICE_MAX_LABEL_CHARS))) {
    return GESHER_CHOICE_CANCEL;
  }
  for (int i = 0; i < request->count; ++i) {
    if (!GesherChoiceTextValid(request->labels[i], GESHER_CHOICE_MAX_LABEL_CHARS)) {
      return GESHER_CHOICE_CANCEL;
    }
  }
  GesherChoiceState state;
  ZeroMemory(&state, sizeof(state));
  state.request = request;
  state.language = GesherUiCurrentLanguage();
  state.thread = GetCurrentThreadId();
  state.result = request->intent_choice ? GESHER_CHOICE_UNAVAILABLE : GESHER_CHOICE_CANCEL;
  if (!GesherChoiceActiveNow(&state) || (request->count == 0 && !request->can_add)) {
    return GESHER_CHOICE_CANCEL;
  }
  union { DWORD alignment; WORD words[128]; } buffer;
  ZeroMemory(&buffer, sizeof(buffer));
  DLGTEMPLATE* dialog = (DLGTEMPLATE*)buffer.words;
  dialog->style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER | DS_SETFONT;
  dialog->dwExtendedStyle = GesherUiRtl(state.language) ? WS_EX_RTLREADING : 0;
  dialog->cx = GESHER_CHOICE_WIDTH;
  dialog->cy = 248;
  WORD* at = (WORD*)(dialog + 1);
  *at++ = 0; /* No menu. */
  *at++ = 0; /* Predefined dialog class. */
  const WCHAR* title = GesherUiText(state.language,
      request->intent_choice ? "intent_chooser_title" : "chooser_title");
  SIZE_T title_chars = wcslen(title) + 1;
  const WCHAR font[] = L"Segoe UI";
  if ((SIZE_T)(at - buffer.words) + title_chars + 1 + sizeof(font) / sizeof(font[0])
      > sizeof(buffer.words) / sizeof(buffer.words[0])) {
    return GESHER_CHOICE_CANCEL;
  }
  for (SIZE_T i = 0; i < title_chars; ++i) *at++ = (WORD)title[i];
  *at++ = 9;
  for (SIZE_T i = 0; i < sizeof(font) / sizeof(font[0]); ++i) *at++ = (WORD)font[i];
  /* Owned by the requesting app's window (dialog_owner.h): an app whose thread
   * waits for the answer (the camera source question) otherwise looks frozen
   * while the dialog sits behind it. */
  HWND owner = GesherDialogOwner(request->owner_pid);
  /* A DialogBox failure can also return zero. Only an explicit dialog action
   * sets state.result, so a window-creation failure cannot select row zero. */
  SetLastError(0);
  INT_PTR shown = DialogBoxIndirectParamW(GetModuleHandleW(NULL), dialog, owner,
      GesherChoiceDialogProc, (LPARAM)&state);
  /* -1 is also an ended dialog's cancel: only a dialog that never ended failed. */
  if (shown == -1 && !state.ended && failure != NULL) {
    failure->error = GetLastError();
    failure->failed = TRUE;
  }
  /* A shown dialog that ended without the user's action (its owner window was
   * destroyed with it) is a cancel, not a missing dialog. */
  if (state.created && !state.ended) state.result = GESHER_CHOICE_CANCEL;
  return state.result;
}

#endif
