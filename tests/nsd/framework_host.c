/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
/* Host natives for the NSD contracts: the shared boundaries plus android.util.Log
 * lines (NsdServiceInfo warns about large TXT), which are dropped. */
#include "../component-caller/framework_host.c"
JNIEXPORT jint JNICALL Java_android_util_Log_println_1native(JNIEnv* env, jclass cls, jint buffer,
                                                             jint priority, jstring tag, jstring msg) {
    (void)env; (void)cls; (void)buffer; (void)priority; (void)tag; (void)msg;
    return 0;
}
