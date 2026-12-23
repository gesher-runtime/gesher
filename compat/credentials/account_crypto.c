/*
 * Copyright (C) 2026 The Gesher Authors
 * SPDX-License-Identifier: Apache-2.0
 *
 * User-scoped DPAPI for the system server. This is at-rest protection and a
 * process-role guard, not a sandbox against arbitrary Windows-user execution.
 */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <shellapi.h>
#include <ntsecapi.h>
#include <jni.h>
#include <stdio.h>
#include <string.h>
#include "../locale/ui_locale.h"
#include "../usb_storage/protected_runtime_role.h"
#include "../windows/dialog_owner.h"

static BOOL server_process = FALSE;
static BOOL standalone_process = FALSE;

static BOOL Equal(const WCHAR* a, const WCHAR* b) {
  while (*a && *a == *b) { ++a; ++b; }
  return *a == *b;
}

static void Fail(JNIEnv* env, const char* type, const char* message) {
  jclass cls = (*env)->FindClass(env, type);
  if (cls != NULL) (*env)->ThrowNew(env, cls, message);
}

static BOOL RequireServer(JNIEnv* env) {
  if (server_process) return TRUE;
  Fail(env, "java/lang/SecurityException", "Account protection is restricted to system_server");
  return FALSE;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* reserved) {
  (void)vm; (void)reserved;
  const int protected_role = GesherProtectedSystemServerRole();
  if (protected_role >= 0) {
    server_process = protected_role == 1;
    standalone_process = FALSE;
    return JNI_VERSION_1_6;
  }
  int count = 0;
  LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &count);
  if (args != NULL) {
    // Only the actual main class, never an app's package/extra argument, authorizes
    // access. ART options precede the first non-option token (apart from -cp value).
    for (int i = 1; i < count; ++i) {
      if (Equal(args[i], L"-cp") || Equal(args[i], L"-classpath")) { ++i; continue; }
      if (args[i][0] == L'-') continue;
      server_process = Equal(args[i], L"com.gesher.server.SystemServer");
      standalone_process = Equal(args[i], L"com.gesher.app.Main");
      break;
    }
    LocalFree(args);
  }
  return JNI_VERSION_1_6;
}

/* DPAPI under the user's key with a fixed per-format entropy, for the system server.
 * A DPAPI failure throws SecurityException, or, with `error_out`, returns NULL and stores
 * the Win32 error there instead (the caller tells a damaged blob from a failure now). */
static jbyteArray CryptFor(JNIEnv* env, jbyteArray input, BOOL protect, const char* purpose,
                           const WCHAR* description, const char* tag, DWORD* error_out) {
  if (!RequireServer(env)) return NULL;
  if (input == NULL) {
    Fail(env, "java/lang/IllegalArgumentException", "Missing account payload");
    return NULL;
  }
  jsize size = (*env)->GetArrayLength(env, input);
  if (size < 0 || size > 16 * 1024 * 1024) {
    Fail(env, "java/lang/IllegalArgumentException", "Account payload too large");
    return NULL;
  }
  BYTE* bytes = (BYTE*)HeapAlloc(GetProcessHeap(), 0, size > 0 ? (SIZE_T)size : 1);
  if (bytes == NULL) {
    Fail(env, "java/lang/OutOfMemoryError", "Account protection allocation failed");
    return NULL;
  }
  (*env)->GetByteArrayRegion(env, input, 0, size, (jbyte*)bytes);
  if ((*env)->ExceptionCheck(env)) {
    SecureZeroMemory(bytes, (SIZE_T)size); HeapFree(GetProcessHeap(), 0, bytes);
    return NULL;
  }
  DATA_BLOB source = {(DWORD)size, bytes};
  DATA_BLOB output = {0, NULL};
  // Fixed application entropy scopes blobs to this format; DPAPI supplies the key.
  DATA_BLOB entropy = {(DWORD)strlen(purpose), (BYTE*)purpose};
  BOOL ok = protect
      ? CryptProtectData(&source, description, &entropy, NULL, NULL,
                         CRYPTPROTECT_UI_FORBIDDEN, &output)
      : CryptUnprotectData(&source, NULL, &entropy, NULL, NULL,
                           CRYPTPROTECT_UI_FORBIDDEN, &output);
  const DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  SecureZeroMemory(bytes, (SIZE_T)size);
  HeapFree(GetProcessHeap(), 0, bytes);
  if (!ok) {
    fprintf(stderr, "%s: DPAPI operation=%s win32=%lu\n", tag,
        protect ? "protect" : "unprotect", (unsigned long)error);
    if (error_out != NULL) {
      *error_out = error;
      return NULL;
    }
    Fail(env, "java/lang/SecurityException", "Windows account protection failed");
    return NULL;
  }
  jbyteArray result = (*env)->NewByteArray(env, (jsize)output.cbData);
  if (result != NULL) {
    (*env)->SetByteArrayRegion(env, result, 0, (jsize)output.cbData, (jbyte*)output.pbData);
  }
  SecureZeroMemory(output.pbData, output.cbData);
  LocalFree(output.pbData);
  return result;
}

static jbyteArray Crypt(JNIEnv* env, jbyteArray input, BOOL protect) {
  return CryptFor(env, input, protect, "Gesher account store v1", L"Gesher accounts",
                  "account-store", NULL);
}

JNIEXPORT jbyteArray GESHER_NATIVE
Java_com_gesher_server_AccountSecretStore_nativeProtect(JNIEnv* env, jclass cls, jbyteArray input) {
  (void)cls; return Crypt(env, input, TRUE);
}

JNIEXPORT jbyteArray GESHER_NATIVE
Java_com_gesher_server_AccountSecretStore_nativeUnprotect(JNIEnv* env, jclass cls, jbyteArray input) {
  (void)cls; return Crypt(env, input, FALSE);
}

/* The keystore's Windows Hello root record, GKR1 (ADR 0102 decision 1). A DPAPI failure
 * returns NULL with its Win32 error in error[0]: the root tells a damaged record (an
 * integrity failure) from one that cannot be opened now. */
JNIEXPORT jbyteArray GESHER_NATIVE
Java_com_gesher_server_HelloKeyRoot_nativeCrypt(JNIEnv* env, jclass cls, jbyteArray input,
                                                jboolean protect, jintArray error) {
  (void)cls;
  if (error == NULL || (*env)->GetArrayLength(env, error) < 1) {
    Fail(env, "java/lang/IllegalArgumentException", "Missing keystore root error slot");
    return NULL;
  }
  DWORD failure = ERROR_SUCCESS;
  jbyteArray result = CryptFor(env, input, protect ? TRUE : FALSE, "Gesher keystore root GKR1",
                               L"Gesher keystore root", "keystore-root", &failure);
  if (result == NULL && failure != ERROR_SUCCESS && !(*env)->ExceptionCheck(env)) {
    jint code = (jint)failure;
    (*env)->SetIntArrayRegion(env, error, 0, 1, &code);
  }
  return result;
}

/* A token's logon session (its AuthenticationId), 0 when it cannot be read. */
static ULONGLONG TokenLogonSession(HANDLE token) {
  TOKEN_STATISTICS statistics;
  DWORD size = 0;
  if (!GetTokenInformation(token, TokenStatistics, &statistics, sizeof(statistics), &size)) {
    return 0;
  }
  return ((ULONGLONG)(DWORD)statistics.AuthenticationId.HighPart << 32)
      | (ULONGLONG)statistics.AuthenticationId.LowPart;
}

/* The system server's logon session, 0 when it cannot be read: the keystore's Windows Hello
 * root counts a record DPAPI answers NTE_BAD_KEY_STATE for as lost only once it failed in two
 * logon sessions (ADR 0102 section 1, decision 4). Under UAC one sign-in has two tokens, the
 * filtered and the elevated one, each with its own AuthenticationId: the smaller of the
 * token's and its linked token's is answered, so that both count as one sign-in. */
JNIEXPORT jlong GESHER_NATIVE
Java_com_gesher_server_HelloKeyRoot_nativeLogonSession(JNIEnv* env, jclass cls) {
  (void)cls;
  if (!RequireServer(env)) return 0;
  HANDLE token = NULL;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return 0;
  ULONGLONG session = TokenLogonSession(token);
  TOKEN_LINKED_TOKEN linked;
  DWORD size = 0;
  if (session != 0
      && GetTokenInformation(token, TokenLinkedToken, &linked, sizeof(linked), &size)) {
    const ULONGLONG other = TokenLogonSession(linked.LinkedToken);
    CloseHandle(linked.LinkedToken);
    if (other != 0 && other < session) session = other;
  }
  CloseHandle(token);
  return (jlong)session;
}

/* HelloKeyRoot.Account's kinds. */
enum { KEYSTORE_ACCOUNT_UNKNOWN = -1, KEYSTORE_ACCOUNT_LOCAL = 0, KEYSTORE_ACCOUNT_DOMAIN = 1,
       KEYSTORE_ACCOUNT_ENTRA = 2 };

/* The Windows user's kind of account, from its SID and the local LSA alone (no network,
 * nothing that waits for a domain controller): LOCAL when the SID (S-1-5-21-...) is in this
 * computer's own account domain (a local account, also one signed in with a Microsoft
 * account), DOMAIN when it is in another domain or in the computer's primary domain (on a
 * domain controller the account domain is the domain itself), ENTRA for an Entra ID account
 * (S-1-12-1-...). Anything else, or anything that cannot be read, is UNKNOWN. Only a LOCAL
 * account's root can be declared lost on NTE_BAD_KEY_STATE (ADR 0102 section 1,
 * decision 4). */
JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_HelloKeyRoot_nativeAccountKind(JNIEnv* env, jclass cls) {
  (void)cls;
  if (!RequireServer(env)) return KEYSTORE_ACCOUNT_UNKNOWN;
  HANDLE token = NULL;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
    return KEYSTORE_ACCOUNT_UNKNOWN;
  }
  union { TOKEN_USER user; BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]; } owner;
  DWORD size = 0;
  const BOOL read = GetTokenInformation(token, TokenUser, &owner, sizeof(owner), &size);
  CloseHandle(token);
  if (!read || owner.user.User.Sid == NULL || !IsValidSid(owner.user.User.Sid)) {
    return KEYSTORE_ACCOUNT_UNKNOWN;
  }
  PSID user = owner.user.User.Sid;
  static const SID_IDENTIFIER_AUTHORITY nt = {SECURITY_NT_AUTHORITY};
  static const SID_IDENTIFIER_AUTHORITY entra = {{0, 0, 0, 0, 0, 12}};
  const PSID_IDENTIFIER_AUTHORITY authority = GetSidIdentifierAuthority(user);
  if (*GetSidSubAuthorityCount(user) < 1) return KEYSTORE_ACCOUNT_UNKNOWN;
  const DWORD first = *GetSidSubAuthority(user, 0);
  if (memcmp(authority, &entra, sizeof(entra)) == 0 && first == 1) {
    return KEYSTORE_ACCOUNT_ENTRA;
  }
  if (memcmp(authority, &nt, sizeof(nt)) != 0 || first != SECURITY_NT_NON_UNIQUE) {
    return KEYSTORE_ACCOUNT_UNKNOWN;
  }
  /* The account's domain against this computer's own account domain. */
  BYTE domain_sid[SECURITY_MAX_SID_SIZE];
  DWORD domain_size = sizeof(domain_sid);
  if (!GetWindowsAccountDomainSid(user, (PSID)domain_sid, &domain_size)) {
    return KEYSTORE_ACCOUNT_UNKNOWN;
  }
  LSA_OBJECT_ATTRIBUTES attributes;
  ZeroMemory(&attributes, sizeof(attributes));
  LSA_HANDLE policy = NULL;
  if (LsaOpenPolicy(NULL, &attributes, POLICY_VIEW_LOCAL_INFORMATION, &policy) != 0) {
    return KEYSTORE_ACCOUNT_UNKNOWN;
  }
  PPOLICY_ACCOUNT_DOMAIN_INFO local = NULL;
  PPOLICY_PRIMARY_DOMAIN_INFO primary = NULL;
  const NTSTATUS queried = LsaQueryInformationPolicy(policy, PolicyAccountDomainInformation,
                                                     (PVOID*)&local);
  const NTSTATUS primary_queried =
      LsaQueryInformationPolicy(policy, PolicyPrimaryDomainInformation, (PVOID*)&primary);
  LsaClose(policy);
  jint kind = KEYSTORE_ACCOUNT_UNKNOWN;
  if (queried == 0 && local != NULL && primary_queried == 0 && primary != NULL
      && local->DomainSid != NULL && IsValidSid(local->DomainSid)) {
    /* A workgroup computer has no primary domain SID. On a domain controller the account
     * domain is the domain itself, so its users are in the primary domain: DOMAIN. */
    const BOOL in_primary = primary->Sid != NULL && IsValidSid(primary->Sid)
        && EqualSid((PSID)domain_sid, primary->Sid);
    if (in_primary) {
      kind = KEYSTORE_ACCOUNT_DOMAIN;
    } else {
      kind = EqualSid((PSID)domain_sid, local->DomainSid) ? KEYSTORE_ACCOUNT_LOCAL
                                                           : KEYSTORE_ACCOUNT_DOMAIN;
    }
  }
  if (local != NULL) LsaFreeMemory(local);
  if (primary != NULL) LsaFreeMemory(primary);
  return kind;
}

#include "keystore_crypto.inc"
#include "permission_dialog.inc"
#include "background_permission_dialog.inc"
#include "review_permission_dialog.inc"
#include "exact_alarm_dialog.inc"
#include "device_admin_dialog.inc"

/* Administration is available only inside the trusted system server library. */
JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_DeviceAdminRequests_nativeAvailable(JNIEnv* env, jclass cls) {
  (void)env; (void)cls;
  return server_process ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_DeviceAdminRequests_nativeConfirm(JNIEnv* env, jclass cls,
        jstring label, jstring description, jboolean supported) {
  (void)cls;
  if (!RequireServer(env) || label == NULL || description == NULL) return JNI_FALSE;
  jsize label_length = (*env)->GetStringLength(env, label);
  jsize description_length = (*env)->GetStringLength(env, description);
  if (label_length > 4096 || description_length > 16384) return JNI_FALSE;
  const jchar* label_chars = (*env)->GetStringChars(env, label, NULL);
  if (label_chars == NULL) return JNI_FALSE;
  const jchar* description_chars = (*env)->GetStringChars(env, description, NULL);
  if (description_chars == NULL) { (*env)->ReleaseStringChars(env, label, label_chars); return JNI_FALSE; }
  /* JNI strings need their own NUL termination before passing to native controls. */
  WCHAR* label_copy = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)label_length + 1) * sizeof(WCHAR));
  WCHAR* description_copy = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)description_length + 1) * sizeof(WCHAR));
  BOOL accepted = FALSE;
  if (label_copy != NULL && description_copy != NULL) {
    memcpy(label_copy, label_chars, label_length * sizeof(WCHAR));
    memcpy(description_copy, description_chars, description_length * sizeof(WCHAR));
  }
  (*env)->ReleaseStringChars(env, description, description_chars);
  (*env)->ReleaseStringChars(env, label, label_chars);
  if (label_copy != NULL && description_copy != NULL)
    accepted = DeviceAdminDialog(GesherUiCurrentLanguage(), label_copy, description_copy, supported);
  if (label_copy != NULL) HeapFree(GetProcessHeap(), 0, label_copy);
  if (description_copy != NULL) HeapFree(GetProcessHeap(), 0, description_copy);
  return supported && accepted ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_ExactAlarmAccessRequests_nativeAvailable(JNIEnv* env, jclass cls) {
  (void)env; (void)cls;
  return server_process ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_ExactAlarmAccessRequests_nativeEdit(JNIEnv* env, jclass cls,
        jobjectArray packages, jbooleanArray allowed) {
  (void)cls;
  if (!RequireServer(env) || packages == NULL || allowed == NULL) return -1;
  jsize count = (*env)->GetArrayLength(env, packages);
  if (count != (*env)->GetArrayLength(env, allowed) || count > 10000) return -1;
  WCHAR** names = (WCHAR**)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
      ((SIZE_T)count + 1) * sizeof(WCHAR*));
  jboolean* values = (jboolean*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)count + 1);
  int result = -1;
  if (names == NULL || values == NULL) goto done;
  (*env)->GetBooleanArrayRegion(env, allowed, 0, count, values);
  if ((*env)->ExceptionCheck(env)) goto done;
  for (jsize i = 0; i < count; ++i) {
    jstring name = (jstring)(*env)->GetObjectArrayElement(env, packages, i);
    if (name == NULL) goto done;
    jsize length = (*env)->GetStringLength(env, name);
    if (length <= 0 || length > 255) { (*env)->DeleteLocalRef(env, name); goto done; }
    names[i] = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)length + 1) * sizeof(WCHAR));
    if (names[i] == NULL) { (*env)->DeleteLocalRef(env, name); goto done; }
    (*env)->GetStringRegion(env, name, 0, length, (jchar*)names[i]);
    (*env)->DeleteLocalRef(env, name);
    if ((*env)->ExceptionCheck(env)) goto done;
  }
  result = ExactAlarmDialog(GesherUiCurrentLanguage(), (const WCHAR* const*)names, values, count);
done:
  if (names != NULL) {
    for (jsize i = 0; i < count; ++i) if (names[i] != NULL) HeapFree(GetProcessHeap(), 0, names[i]);
    HeapFree(GetProcessHeap(), 0, names);
  }
  if (values != NULL) HeapFree(GetProcessHeap(), 0, values);
  return result;
}

typedef int (*ConsentDialog)(enum GesherUiLanguage, const WCHAR*, const WCHAR*);

// `failure` is the result when no dialog could be shown; it is never a user decision.
static jint Consent(JNIEnv* env, jstring label, jstring permissions, ConsentDialog show, int failure) {
  // Both runtime entry points host PermissionRequests, whose Java service
  // authenticates the requesting APK/activity. Account storage and account
  // token consent continue to require the separate system-server role.
  if (!server_process && !standalone_process) {
    Fail(env, "java/lang/SecurityException", "Permission consent requires an active runtime");
    return failure;
  }
  if (label == NULL || permissions == NULL) return failure;
  jsize ln = (*env)->GetStringLength(env, label);
  jsize pn = (*env)->GetStringLength(env, permissions);
  if (ln > 1024 || pn > 8192) return failure;
  enum GesherUiLanguage lang = GesherUiCurrentLanguage();
  SIZE_T length = (SIZE_T)ln + (SIZE_T)pn + 2;
  WCHAR* text = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, length * sizeof(WCHAR));
  if (text == NULL) return failure;
  WCHAR* permission_text = text + ln + 1;
  (*env)->GetStringRegion(env, label, 0, ln, (jchar*)text);
  (*env)->GetStringRegion(env, permissions, 0, pn, (jchar*)permission_text);
  if ((*env)->ExceptionCheck(env)) { HeapFree(GetProcessHeap(), 0, text); return failure; }
  int decision = show(lang, text, permission_text);
  HeapFree(GetProcessHeap(), 0, text);
  return decision;
}

JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_PermissionRequests_nativeConfirm(JNIEnv* env, jclass cls,
                                                       jstring label, jstring permissions) {
  (void)cls;
  return Consent(env, label, permissions, PermissionDialog, PERMISSION_DISMISSED);
}

JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_PermissionRequests_nativeConfirmBackground(JNIEnv* env, jclass cls,
                                                                 jstring label, jstring permissions) {
  (void)cls;
  return Consent(env, label, permissions, BackgroundPermissionDialog, BACKGROUND_UNAVAILABLE);
}

JNIEXPORT jint GESHER_NATIVE
Java_com_gesher_server_PermissionRequests_nativeReviewPermissions(JNIEnv* env, jclass cls,
        jstring label, jobjectArray groups, jbooleanArray enabled, jbooleanArray changeable) {
  (void)cls;
  if (!server_process && !standalone_process) {
    Fail(env, "java/lang/SecurityException", "Permission review requires an active runtime");
    return REVIEW_UNAVAILABLE;
  }
  if (label == NULL || groups == NULL || enabled == NULL || changeable == NULL) return REVIEW_UNAVAILABLE;
  jsize ln = (*env)->GetStringLength(env, label);
  jsize count = (*env)->GetArrayLength(env, groups);
  if (ln <= 0 || ln > 1024 || count <= 0 || count > REVIEW_MAX_GROUPS
      || count != (*env)->GetArrayLength(env, enabled)
      || count != (*env)->GetArrayLength(env, changeable)) {
    return REVIEW_UNAVAILABLE;
  }
  WCHAR* label_text = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)ln + 1) * sizeof(WCHAR));
  WCHAR** group_names = (WCHAR**)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)count + 1) * sizeof(WCHAR*));
  jboolean values[REVIEW_MAX_GROUPS], initial[REVIEW_MAX_GROUPS], mutable[REVIEW_MAX_GROUPS];
  int decision = REVIEW_UNAVAILABLE;
  if (label_text == NULL || group_names == NULL) goto done;
  (*env)->GetStringRegion(env, label, 0, ln, (jchar*)label_text);
  if ((*env)->ExceptionCheck(env)) goto done;
  (*env)->GetBooleanArrayRegion(env, enabled, 0, count, values);
  if ((*env)->ExceptionCheck(env)) goto done;
  memcpy(initial, values, (SIZE_T)count * sizeof(jboolean));
  (*env)->GetBooleanArrayRegion(env, changeable, 0, count, mutable);
  if ((*env)->ExceptionCheck(env)) goto done;
  for (jsize i = 0; i < count; ++i) {
    jstring group = (jstring)(*env)->GetObjectArrayElement(env, groups, i);
    if (group == NULL) goto done;
    jsize length = (*env)->GetStringLength(env, group);
    if (length <= 0 || length > 1024) { (*env)->DeleteLocalRef(env, group); goto done; }
    group_names[i] = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, ((SIZE_T)length + 1) * sizeof(WCHAR));
    if (group_names[i] == NULL) { (*env)->DeleteLocalRef(env, group); goto done; }
    (*env)->GetStringRegion(env, group, 0, length, (jchar*)group_names[i]);
    (*env)->DeleteLocalRef(env, group);
    if ((*env)->ExceptionCheck(env)) goto done;
  }
  decision = ReviewPermissionDialog(GesherUiCurrentLanguage(), label_text,
      (const WCHAR* const*)group_names, values, mutable, (int)count);
  if (decision == REVIEW_ALLOWED) {
    // Preserve enforced values at the JNI boundary as well as in the dialog.
    for (jsize i = 0; i < count; ++i) if (!mutable[i]) values[i] = initial[i];
    (*env)->SetBooleanArrayRegion(env, enabled, 0, count, values);
    if ((*env)->ExceptionCheck(env)) decision = REVIEW_UNAVAILABLE;
  }
done:
  if (group_names != NULL) {
    for (jsize i = 0; i < count; ++i) if (group_names[i] != NULL) HeapFree(GetProcessHeap(), 0, group_names[i]);
    HeapFree(GetProcessHeap(), 0, group_names);
  }
  if (label_text != NULL) HeapFree(GetProcessHeap(), 0, label_text);
  return decision;
}

JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_AccountManagerService_nativeConfirmToken(JNIEnv* env, jclass cls,
        jstring package_name, jstring account_name, jstring token_type) {
  (void)cls;
  if (!RequireServer(env)) return JNI_FALSE;
  if (package_name == NULL || account_name == NULL || token_type == NULL) return JNI_FALSE;
  jsize lengths[3] = {(*env)->GetStringLength(env, package_name),
      (*env)->GetStringLength(env, account_name), (*env)->GetStringLength(env, token_type)};
  if (lengths[0] > 1024 || lengths[1] > 2048 || lengths[2] > 2048) return JNI_FALSE;
  enum GesherUiLanguage lang = GesherUiCurrentLanguage();
  const WCHAR* parts[3] = {GesherUiText(lang, "account_prefix"),
                          GesherUiText(lang, "account_name"), GesherUiText(lang, "account_token")};
  SIZE_T total = (SIZE_T)lengths[0] + (SIZE_T)lengths[1] + (SIZE_T)lengths[2]
      + wcslen(parts[0]) + wcslen(parts[1]) + wcslen(parts[2]) + 7;
  WCHAR* text = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total * sizeof(WCHAR));
  if (text == NULL) return JNI_FALSE;
  jstring values[3] = {package_name, account_name, token_type};
  SIZE_T at = 0;
  for (int n = 0; n < 3; ++n) {
    const WCHAR* part = parts[n];
    while (*part != 0) text[at++] = *part++;
    text[at++] = 0x2068;
    (*env)->GetStringRegion(env, values[n], 0, lengths[n], (jchar*)(text + at));
    at += (SIZE_T)lengths[n];
    text[at++] = 0x2069;
  }
  if ((*env)->ExceptionCheck(env)) { HeapFree(GetProcessHeap(), 0, text); return JNI_FALSE; }
  // The shared host prompt keeps No as the default, including Esc and close.
  BOOL allowed = GesherHostPrompt(GesherUiText(lang, "account_title"), text,
      GesherUiText(lang, "permission_allow"), GesherUiText(lang, "permission_deny"),
      GesherUiRtl(lang), NULL, MB_ICONQUESTION);
  SecureZeroMemory(text, total * sizeof(WCHAR));
  HeapFree(GetProcessHeap(), 0, text);
  return allowed ? JNI_TRUE : JNI_FALSE;
}

#include "account_chooser.inc"

JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_SandboxOptOut_nativeConfirm(JNIEnv* env, jclass cls, jstring package_name) {
  (void)cls;
  if (!RequireServer(env) || package_name == NULL) return JNI_FALSE;
  jsize name_length = (*env)->GetStringLength(env, package_name);
  if (name_length <= 0 || name_length > 255) return JNI_FALSE;
  WCHAR text[1024] = {0};
  text[0] = 0x2068;
  (*env)->GetStringRegion(env, package_name, 0, name_length, (jchar*)(text + 1));
  if ((*env)->ExceptionCheck(env)) return JNI_FALSE;
  text[name_length + 1] = 0x2069;
  text[name_length + 2] = L'\n';
  text[name_length + 3] = L'\n';
  enum GesherUiLanguage lang = GesherUiCurrentLanguage();
  const WCHAR* warning = GesherUiText(lang, "sandbox_override_warning");
  size_t warning_length = wcslen(warning);
  if (warning_length + name_length + 5 > sizeof(text) / sizeof(text[0])) return JNI_FALSE;
  memcpy(text + name_length + 4, warning, (warning_length + 1) * sizeof(WCHAR));
  return GesherHostPrompt(GesherUiText(lang, "sandbox_override_title"), text,
      GesherUiText(lang, "sandbox_override_accept"), GesherUiText(lang, "chooser_cancel"),
      GesherUiRtl(lang), NULL, MB_ICONWARNING) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean GESHER_NATIVE
Java_com_gesher_server_WindowsLocation_nativePromptEnable(JNIEnv* env, jclass cls,
    jstring app_label) {
  (void)cls;
  if (!RequireServer(env) || app_label == NULL) return JNI_FALSE;
  enum GesherUiLanguage lang = GesherUiCurrentLanguage();
  const WCHAR* pattern = GesherUiText(lang, "location_off_prompt");
  jsize label_len = (*env)->GetStringLength(env, app_label);
  if (label_len <= 0 || label_len > 256) return JNI_FALSE;
  SIZE_T pattern_len = (SIZE_T)wcslen(pattern);
  SIZE_T total = pattern_len + (SIZE_T)label_len + 1;
  WCHAR* text = (WCHAR*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, total * sizeof(WCHAR));
  if (text == NULL) return JNI_FALSE;
  SIZE_T at = 0;
  BOOL replaced = FALSE;
  for (SIZE_T i = 0; i < pattern_len;) {
    if (!replaced && i + 2 < pattern_len
        && pattern[i] == L'{' && pattern[i + 1] == L'0' && pattern[i + 2] == L'}') {
      (*env)->GetStringRegion(env, app_label, 0, label_len, (jchar*)(text + at));
      if ((*env)->ExceptionCheck(env)) { HeapFree(GetProcessHeap(), 0, text); return JNI_FALSE; }
      at += (SIZE_T)label_len;
      i += 3;
      replaced = TRUE;
    } else {
      text[at++] = pattern[i++];
    }
  }
  text[at] = 0;
  BOOL open = GesherHostPrompt(GesherUiText(lang, "brand"), text,
      GesherUiText(lang, "location_off_open"), GesherUiText(lang, "location_off_later"),
      GesherUiRtl(lang), NULL, MB_ICONINFORMATION);
  HeapFree(GetProcessHeap(), 0, text);
  return open ? JNI_TRUE : JNI_FALSE;
}
