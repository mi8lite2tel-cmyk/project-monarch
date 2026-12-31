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

// A question to a server, with everything that has to be right for both directions.
class Connection {
 public:
  Connection(JNIEnv* e, const std::string& url) : e_(e), url_(url) {
    jobject address = checked(create(e, "java/net/URL", "(Ljava/lang/String;)V", e->NewStringUTF(url.c_str())));
    c_ = checked(call(e, address, "openConnection", "()Ljava/net/URLConnection;"));
    for (const char* limit : {"setConnectTimeout", "setReadTimeout"}) set(limit, "(I)V", jint(30'000));
    tell("User-Agent", "Monarch");  // Java would tell the model of the phone
    tell("Accept-Encoding", "identity");
  }
  // Java goes on after an exception as if nothing was, so every call goes through this.
  template <class T> T checked(T v) { check(e_, url_); return v; }
  void set(const char* name, const char* signature, auto... v) { callVoid(e_, c_, name, signature, v...), check(e_, url_); }
  void tell(const std::string& name, const std::string& value) {
    set("setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V", e_->NewStringUTF(name.c_str()), e_->NewStringUTF(value.c_str()));
  }
  void give(const std::string& body) {
    set("setDoOutput", "(Z)V", jboolean(true));
    set("setRequestMethod", "(Ljava/lang/String;)V", e_->NewStringUTF("POST"));
    set("setFixedLengthStreamingMode", "(I)V", jint(body.size()));
    jbyteArray array = checked(e_->NewByteArray(jsize(body.size())));
    e_->SetByteArrayRegion(array, 0, jsize(body.size()), reinterpret_cast<const jbyte*>(body.data()));
    jobject out = checked(call(e_, c_, "getOutputStream", "()Ljava/io/OutputStream;"));
    callVoid(e_, out, "write", "([B)V", array), check(e_, url_);
    callVoid(e_, out, "close", "()V"), check(e_, url_);
  }
  int code() { return checked(e_->CallIntMethod(c_, checked(e_->GetMethodID(e_->GetObjectClass(c_), "getResponseCode", "()I")))); }
  void take(const std::function<void(const void*, size_t)>& take) {
    const jlong size = checked(e_->CallLongMethod(c_, checked(e_->GetMethodID(e_->GetObjectClass(c_), "getContentLengthLong", "()J"))));  // -1: not known
    jlong have = 0;
    jobject in = checked(call(e_, c_, "getInputStream", "()Ljava/io/InputStream;"));
    const jmethodID read = checked(e_->GetMethodID(e_->GetObjectClass(in), "read", "([B)I"));
    constexpr jsize kPiece = 1 << 17;
    std::vector<jbyte> piece(size_t{kPiece});
    jbyteArray array = checked(e_->NewByteArray(kPiece));
    for (jint n; (n = checked(e_->CallIntMethod(in, read, array))) >= 0;) {
      e_->GetByteArrayRegion(array, 0, n, piece.data());
      take(piece.data(), size_t(n));
      have += n;
    }
    if (have < size) throw std::runtime_error(url_ + ": the connection broke off");
    callVoid(e_, in, "close", "()V");
  }

 private:
  JNIEnv* e_;
  const std::string& url_;
  jobject c_;
};

}  // namespace

void load(JavaVM* vm, const std::string& url, uint64_t from, const std::function<void(const void*, size_t)>& take) {
  const Attached attached(vm);
  Connection c(attached.env, url);
  if (from) c.tell("Range", "bytes=" + std::to_string(from) + "-");
  if (const int code = c.code(); code != (from ? 206 : 200)) throw std::runtime_error(url + ": the server answers " + std::to_string(code));
  c.take(take);
}

Answer post(JavaVM* vm, const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers, const std::string& body) {
  const Attached attached(vm);
  Connection c(attached.env, url);
  for (auto& [name, value] : headers) c.tell(name, value);
  c.give(body);
  Answer a{c.code(), {}};
  if (a.code / 100 == 2) c.take([&](const void* p, size_t n) { if (a.text.size() < 1 << 16) a.text.append(static_cast<const char*>(p), n); });
  return a;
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
