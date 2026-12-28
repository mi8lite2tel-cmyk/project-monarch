#pragma once
#include <jni.h>

// Calls of Java methods by their names. Only for the main thread.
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
