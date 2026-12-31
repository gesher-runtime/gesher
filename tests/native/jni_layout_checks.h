// The words after the JNIEnv and JavaVM tables, as on a device (issue #986):
// ART's JNIEnvExt holds self_ (the thread) and then vm_ (the JavaVM GetJavaVM
// gives), and JavaVMExt holds runtime_ after its table. Some libraries read
// them directly; checked in JniTest and Arm64Jni.
#pragma once

#include <jni.h>
#include <stdio.h>

static int jni_device_layout(JNIEnv* env, JavaVM* vm) {
  void* const* env_words = (void* const*)env;
  void* const* vm_words = (void* const*)vm;
  int ok = 1;
  if (env_words[1] == NULL) {
    puts("    env+8 (JNIEnvExt::self_) is null");
    ok = 0;
  }
  if (env_words[2] != (void*)vm) {
    puts("    env+16 (JNIEnvExt::vm_) is not the JavaVM GetJavaVM gives");
    ok = 0;
  }
  if (vm_words[1] == NULL) {
    puts("    vm+8 (JavaVMExt::runtime_) is null");
    ok = 0;
  }
  return ok;
}
