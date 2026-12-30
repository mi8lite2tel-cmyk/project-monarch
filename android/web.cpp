#include "web.h"

#include <algorithm>
#include <cstdio>
#include <stdexcept>

#include "java.h"

namespace monarch_app {
namespace {

std::string text(JNIEnv* e, jobject s) {
  if (!s) return {};
  const char* p = e->GetStringUTFChars(static_cast<jstring>(s), nullptr);
  std::string r = p ? p : "";
  if (p) e->ReleaseStringUTFChars(static_cast<jstring>(s), p);
  return r;
}

// Java goes on after an exception as if nothing was, so every call is followed by this.
void check(JNIEnv* e, const std::string& url) {
  jthrowable t = e->ExceptionOccurred();
  if (!t) return;
  e->ExceptionClear();
  const std::string what = text(e, call(e, t, "toString", "()Ljava/lang/String;"));
  e->ExceptionClear();
  throw std::runtime_error(url + ": " + what);
}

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

}  // namespace

void load(JavaVM* vm, const std::string& url, uint64_t from, const std::function<void(const void*, size_t)>& take) {
  const Attached attached(vm);
  JNIEnv* e = attached.env;
  auto checked = [&](auto v) { check(e, url); return v; };
  jobject address = checked(create(e, "java/net/URL", "(Ljava/lang/String;)V", e->NewStringUTF(url.c_str())));
  jobject c = checked(call(e, address, "openConnection", "()Ljava/net/URLConnection;"));
  for (const char* limit : {"setConnectTimeout", "setReadTimeout"}) callVoid(e, c, limit, "(I)V", jint(30'000)), check(e, url);
  auto ask = [&](const char* name, const std::string& value) {
    callVoid(e, c, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V", e->NewStringUTF(name), e->NewStringUTF(value.c_str()));
    check(e, url);
  };
  ask("User-Agent", "Monarch");  // Java would tell the model of the phone
  ask("Accept-Encoding", "identity");
  if (from) ask("Range", "bytes=" + std::to_string(from) + "-");
  const jint code = checked(e->CallIntMethod(c, checked(e->GetMethodID(e->GetObjectClass(c), "getResponseCode", "()I"))));
  if (code != (from ? 206 : 200)) throw std::runtime_error(url + ": the server answers " + std::to_string(code));
  const jlong size = checked(e->CallLongMethod(c, checked(e->GetMethodID(e->GetObjectClass(c), "getContentLengthLong", "()J"))));  // -1: not known
  jlong have = 0;
  jobject in = checked(call(e, c, "getInputStream", "()Ljava/io/InputStream;"));
  const jmethodID read = checked(e->GetMethodID(e->GetObjectClass(in), "read", "([B)I"));
  constexpr jsize kPiece = 1 << 17;
  std::vector<jbyte> piece(size_t{kPiece});
  jbyteArray array = checked(e->NewByteArray(kPiece));
  for (jint n; (n = checked(e->CallIntMethod(in, read, array))) >= 0;) {
    e->GetByteArrayRegion(array, 0, n, piece.data());
    take(piece.data(), size_t(n));
    have += n;
  }
  if (have < size) throw std::runtime_error(url + ": the connection broke off");
  callVoid(e, in, "close", "()V");
}

std::vector<std::string> nameServers(JNIEnv* e, jobject activity) {
  std::vector<std::string> all;
  if (e->PushLocalFrame(64)) return all;
  try {
    auto ask = [&](jobject o, const char* name, const char* signature, auto... v) {
      jobject r = o ? call(e, o, name, signature, v...) : nullptr;
      check(e, name);
      return r;
    };
    jobject manager = ask(activity, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", e->NewStringUTF("connectivity"));
    jobject network = ask(manager, "getActiveNetwork", "()Landroid/net/Network;");
    jobject properties = network ? ask(manager, "getLinkProperties", "(Landroid/net/Network;)Landroid/net/LinkProperties;", network) : nullptr;
    jobject servers = ask(properties, "getDnsServers", "()Ljava/util/List;");
    const jint count = servers ? e->CallIntMethod(servers, e->GetMethodID(e->GetObjectClass(servers), "size", "()I")) : 0;
    for (jint i = 0; i < std::min(count, 3); i++) all.push_back(text(e, ask(ask(servers, "get", "(I)Ljava/lang/Object;", i), "getHostAddress", "()Ljava/lang/String;")));
  } catch (std::exception& error) {
    fprintf(stderr, "monarch: no name servers: %s\n", error.what());
  }
  e->ExceptionClear();
  e->PopLocalFrame(nullptr);
  return all;
}

}  // namespace monarch_app
