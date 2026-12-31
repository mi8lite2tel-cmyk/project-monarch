#pragma once
#include <jni.h>

#include <stdexcept>

// Calls of Java methods by their names. For the main thread, and others while they are Attached.
inline jobject call(JNIEnv* e, jobject o, const char* name, const char* signature, auto... v) {
  return e->CallObjectMethod(o, e->GetMethodID(e->GetObjectClass(o), name, signature), v...);
}
inline void callVoid(JNIEnv* e, jobject o, const char* name, const char* signature, auto... v) {
  e->CallVoidMethod(o, e->GetMethodID(e->GetObjectClass(o), name, signature), v...);
}
inline jobject create(JNIEnv* e, const char* type, const char* signature, auto... v) {
  jclass c = e->FindClass(type);
  return e->NewObject(c, e->GetMethodID(c, "<init>", signature), v...);
}
inline void forgetExceptions(JNIEnv* e) {
  if (e->ExceptionCheck()) { e->ExceptionDescribe(); e->ExceptionClear(); }
}

// Java in a thread that Java has not started. What it returns goes away at the end.
class Attached {
 public:
  explicit Attached(JavaVM* vm) : vm_(vm) {
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
#ifndef _JAVASOFT_JNI_H_  // Android and the computer differ here
      attached_ = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
#else
      attached_ = vm->AttachCurrentThread(reinterpret_cast<void**>(&env), nullptr) == JNI_OK;
#endif
      if (!attached_) throw std::runtime_error("no Java in this thread");
    }
    e_ = env->PushLocalFrame(64) == 0;
  }
  ~Attached() {
    env->ExceptionClear();
    if (e_) env->PopLocalFrame(nullptr);
    if (attached_) vm_->DetachCurrentThread();
  }
  JNIEnv* env = nullptr;

 private:
  JavaVM* vm_;
  bool attached_ = false, e_ = false;
};
