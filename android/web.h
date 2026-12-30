// Files from the internet, with what Java brings for that: it knows the certificates of the phone.
#pragma once
#include <jni.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace monarch_app {

// Loads from the byte `from` on and gives the pieces to `take`. For any thread. Throws if
// the server refuses or the connection breaks.
void load(JavaVM*, const std::string& url, uint64_t from, const std::function<void(const void*, size_t)>& take);

// Where the phone asks for addresses of computers. Only for the main thread; empty if it does not tell.
std::vector<std::string> nameServers(JNIEnv*, jobject activity);

}  // namespace monarch_app
