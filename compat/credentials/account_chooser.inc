/* Copyright (C) 2026 The Gesher Authors. SPDX-License-Identifier: Apache-2.0 */
/* Included by account_crypto.c: shares its existing system-server role guard. */

/* The dialog itself is compat/windows/choice_dialog.h, which the installed
 * device's desktop-user helper shows too (kChoose). This file holds the JNI
 * side: the Java text copied and checked, and the lifetime predicate. */
#include "../windows/choice_dialog.h"

enum {
  ACCOUNT_CHOOSER_MAX_LABELS = GESHER_CHOICE_MAX_LABELS,
  ACCOUNT_CHOOSER_MAX_LABEL_CHARS = GESHER_CHOICE_MAX_LABEL_CHARS,
  ACCOUNT_CHOOSER_MAX_PACKAGE_CHARS = GESHER_CHOICE_MAX_PACKAGE_CHARS
};

typedef struct {
  JNIEnv* env;
  jobject is_active;
  jmethodID active_method;
  jsize count;
  WCHAR* prompt;
  SIZE_T prompt_bytes;
  BOOL selectable[ACCOUNT_CHOOSER_MAX_LABELS];
  WCHAR* package_name;
  SIZE_T package_bytes;
  WCHAR* labels[ACCOUNT_CHOOSER_MAX_LABELS];
  SIZE_T label_bytes[ACCOUNT_CHOOSER_MAX_LABELS];
} AccountChooserState;

static void AccountChooserFree(AccountChooserState* state) {
  for (jsize i = 0; i < state->count; ++i) {
    if (state->labels[i] != NULL) {
      SecureZeroMemory(state->labels[i], state->label_bytes[i]);
      HeapFree(GetProcessHeap(), 0, state->labels[i]);
    }
  }
  if (state->prompt != NULL) {
    SecureZeroMemory(state->prompt, state->prompt_bytes);
    HeapFree(GetProcessHeap(), 0, state->prompt);
  }
  if (state->package_name != NULL) {
    SecureZeroMemory(state->package_name, state->package_bytes);
    HeapFree(GetProcessHeap(), 0, state->package_name);
  }
  SecureZeroMemory(state, sizeof(*state));
}

static WCHAR* AccountChooserCopy(JNIEnv* env, jstring text, jsize maximum, SIZE_T* bytes) {
  if (text == NULL) {
    Fail(env, "java/lang/IllegalArgumentException", "Missing account chooser text");
    return NULL;
  }
  jsize length = (*env)->GetStringLength(env, text);
  if (length <= 0 || length > maximum) {
    Fail(env, "java/lang/IllegalArgumentException", "Invalid account chooser text length");
    return NULL;
  }
  *bytes = ((SIZE_T)length + 1) * sizeof(WCHAR);
  WCHAR* copy = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, *bytes);
  if (copy == NULL) {
    Fail(env, "java/lang/OutOfMemoryError", "Account chooser allocation failed");
    return NULL;
  }
  (*env)->GetStringRegion(env, text, 0, length, (jchar*)copy);
  BOOL valid = !(*env)->ExceptionCheck(env);
  for (jsize i = 0; valid && i < length; ++i) valid = copy[i] != 0;
  if (!valid) {
    SecureZeroMemory(copy, *bytes);
    HeapFree(GetProcessHeap(), 0, copy);
    if (!(*env)->ExceptionCheck(env)) {
      Fail(env, "java/lang/IllegalArgumentException", "Invalid account chooser text");
    }
    return NULL;
  }
  return copy;
}

/* choice_dialog.h asks on the JNI thread that showed the dialog (it checks the
 * thread): no JNIEnv or local reference crosses a thread boundary, and no JVM
 * reference survives nativeChoose. */
static BOOL AccountChooserActive(void* context) {
  AccountChooserState* state = (AccountChooserState*)context;
  JNIEnv* env = state->env;
  if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); return FALSE; }
  jboolean active = (*env)->CallBooleanMethod(env, state->is_active, state->active_method);
  if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); return FALSE; }
  return active == JNI_TRUE;
}

static jint ChoiceDialog(JNIEnv* env, jstring package_name, jobjectArray labels,
        jboolean can_add, jobject is_active, jstring prompt, BOOL intent_choice, jbooleanArray enabled,
        DWORD owner_pid) {
  if (!RequireServer(env)) return -1;
  if (package_name == NULL || labels == NULL || is_active == NULL) {
    Fail(env, "java/lang/IllegalArgumentException", "Missing account chooser input");
    return -1;
  }
  jsize count = (*env)->GetArrayLength(env, labels);
  if (count < 0 || count > (intent_choice ? ACCOUNT_CHOOSER_MAX_LABELS
                                          : GESHER_CHOICE_MAX_ACCOUNT_LABELS)) {
    Fail(env, "java/lang/IllegalArgumentException", "Too many account chooser rows");
    return -1;
  }
  jclass supplier = (*env)->FindClass(env, "java/util/function/BooleanSupplier");
  if (supplier == NULL) return -1;
  if (!(*env)->IsInstanceOf(env, is_active, supplier)) {
    (*env)->DeleteLocalRef(env, supplier);
    Fail(env, "java/lang/IllegalArgumentException", "Invalid account chooser lifetime predicate");
    return -1;
  }
  jmethodID active_method = (*env)->GetMethodID(env, supplier, "getAsBoolean", "()Z");
  (*env)->DeleteLocalRef(env, supplier);
  if (active_method == NULL) return -1;
  AccountChooserState state = {0};
  state.env = env;
  state.is_active = is_active;
  state.active_method = active_method;
  state.count = count;
  if (enabled != NULL && (*env)->GetArrayLength(env, enabled) != count) {
    Fail(env, "java/lang/IllegalArgumentException", "Mismatched intent chooser enabled rows");
    return -3;
  }
  jboolean enabled_values[ACCOUNT_CHOOSER_MAX_LABELS];
  if (enabled != NULL) {
    (*env)->GetBooleanArrayRegion(env, enabled, 0, count, enabled_values);
    if ((*env)->ExceptionCheck(env)) return -3;
  }
  for (jsize i = 0; i < count; ++i) state.selectable[i] = enabled == NULL || enabled_values[i] == JNI_TRUE;
  if (prompt != NULL) {
    state.prompt = AccountChooserCopy(env, prompt, ACCOUNT_CHOOSER_MAX_LABEL_CHARS, &state.prompt_bytes);
    if (state.prompt == NULL) { AccountChooserFree(&state); return -3; }
  }
  state.package_name = AccountChooserCopy(env, package_name, ACCOUNT_CHOOSER_MAX_PACKAGE_CHARS,
      &state.package_bytes);
  if (state.package_name == NULL) { AccountChooserFree(&state); return -1; }
  for (jsize i = 0; i < count; ++i) {
    jstring label = (jstring)(*env)->GetObjectArrayElement(env, labels, i);
    if ((*env)->ExceptionCheck(env)) { AccountChooserFree(&state); return -1; }
    state.labels[i] = AccountChooserCopy(env, label, ACCOUNT_CHOOSER_MAX_LABEL_CHARS, &state.label_bytes[i]);
    if (label != NULL) (*env)->DeleteLocalRef(env, label);
    if (state.labels[i] == NULL) { AccountChooserFree(&state); return -1; }
  }
  GesherChoiceRequest request;
  ZeroMemory(&request, sizeof(request));
  request.package_name = state.package_name;
  request.prompt = state.prompt;
  request.labels = (const WCHAR* const*)state.labels;
  request.selectable = state.selectable;
  request.count = (int)count;
  request.can_add = can_add == JNI_TRUE;
  request.intent_choice = intent_choice;
  request.owner_pid = owner_pid;
  request.active = AccountChooserActive;
  request.context = &state;
  GesherChoiceFailure failure;
  jint result = GesherChoiceDialogShow(&request, &failure);
  /* No dialog opened: the caller falls back silently (the camera source
   * question uses the camera), so the reason goes to the log. */
  if (failure.failed) {
    fprintf(stderr, "%s: DialogBoxIndirectParamW failed, win32=%lu\n",
        intent_choice ? "intent chooser" : "account chooser", (unsigned long)failure.error);
    fflush(stderr);
  }
  AccountChooserFree(&state);
  return result;
}


JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_AccountChooser_nativeChoose(JNIEnv* env, jclass cls,
        jstring package_name, jobjectArray labels, jboolean can_add, jobject is_active) {
  (void)cls;
  return ChoiceDialog(env, package_name, labels, can_add, is_active, NULL, FALSE, NULL, 0);
}

JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_IntentChooser_nativeAvailable(JNIEnv* env, jclass cls) {
  (void)cls;
  if (!RequireServer(env)) return JNI_FALSE;
  USEROBJECTFLAGS flags = {0};
  DWORD bytes = 0;
  HWINSTA station = GetProcessWindowStation();
  return station != NULL && GetUserObjectInformationW(station, UOI_FLAGS, &flags,
      sizeof(flags), &bytes) && (flags.dwFlags & WSF_VISIBLE) != 0 ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_IntentChooser_nativeChoose(JNIEnv* env, jclass cls,
        jstring requester, jstring title, jobjectArray labels, jbooleanArray enabled,
        jint owner_pid, jobject is_active) {
  (void)cls;
  if (title == NULL || enabled == NULL) {
    Fail(env, "java/lang/IllegalArgumentException", "Missing intent chooser title");
    return -3;
  }
  return ChoiceDialog(env, requester, labels, JNI_FALSE, is_active, title, TRUE, enabled,
      owner_pid > 0 ? (DWORD)owner_pid : 0);
}
