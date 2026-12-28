// The ARM64 half of the sound bridge: takes what the program wrote into the ring
// (ring.h) and gives it to AAudio. On other systems, for tests, the sound goes to
// the file MONARCH_SOUND as fast as it would be heard, or nowhere.
#include <errno.h>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../../runtime/internal.h"
#include "ring.h"

#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#include <dlfcn.h>
#endif

using namespace monarch_runtime;

namespace {

std::atomic<bool> g_paused = false;

template <class T> T get(const T& v) { return __atomic_load_n(&v, __ATOMIC_ACQUIRE); }

uint32_t sampleBytes(uint32_t format) { return format == SOUND_U8 ? 1 : format == SOUND_S16 ? 2 : 4; }

float sample(const uint8_t* p, uint32_t format) {
  switch (format) {
    case SOUND_U8: return float(int(*p) - 128) / 128;
    case SOUND_S16: { int16_t v; memcpy(&v, p, 2); return float(v) / 32768; }
    case SOUND_S32: { int32_t v; memcpy(&v, p, 4); return float(v) / 2147483648.f; }
    default: { float v; memcpy(&v, p, 4); return v; }
  }
}

// One frame in stereo. Channels in the order of ALSA: front left and right, rear, centre, bass, side.
void mix(const uint8_t* p, uint32_t format, uint32_t channels, float* out) {
  const uint32_t step = sampleBytes(format);
  auto at = [&](uint32_t c) { return sample(p + c * step, format); };
  if (channels == 1) { out[0] = out[1] = at(0); return; }
  out[0] = at(0);
  out[1] = at(1);
  for (uint32_t c = 2; c < channels; c++) {
    const float v = at(c) * 0.7071f;
    if (channels > 4 && (c == 4 || c == 5)) { out[0] += v; out[1] += v; }
    else out[c & 1] += v;
  }
}

// Fills `out` with stereo from the ring, silence where there is nothing. Returns the frames that were there.
// Runs on the thread of the player: it must not wait for anything.
uint32_t take(SoundRing& r, float* out, uint32_t frames) {
  uint32_t n = 0;
  uint64_t played = std::max(r.played, get(r.dropped));
  if (get(r.running) && !g_paused.load(std::memory_order_relaxed)) {
    n = uint32_t(std::min<uint64_t>(frames, get(r.written) - played));
    const uint32_t bytes = sampleBytes(r.format) * r.channels;
    for (uint32_t i = 0; i < n; i++) mix(r.data + (played + i) % r.size * bytes, r.format, r.channels, out + i * 2);
  }
  std::fill(out + n * 2, out + frames * 2, 0.f);
  if (played + n != r.played) {
    __atomic_store_n(&r.played, played + n, __ATOMIC_RELEASE);
    __atomic_fetch_add(&r.turn, 1, __ATOMIC_ACQ_REL);
    syscall(SYS_futex, &r.turn, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
  }
  return n;
}

#ifdef __ANDROID__
class Player {
 public:
  explicit Player(SoundRing& r) : ring_(r) {
    if (!openStream()) throw EIO;
  }
  ~Player() {
    closing_ = true;
    if (helper_.joinable()) helper_.join();
    closeStream();
  }

 private:
  // Loaded by name, so that tests without a phone can be linked without it.
  template <class F> static F* find(const char* name) {
    static void* library = dlopen("libaaudio.so", RTLD_NOW);
    auto* f = library ? reinterpret_cast<F*>(dlsym(library, name)) : nullptr;
    if (!f) throw ENODEV;
    return f;
  }
#define AAUDIO(name) find<decltype(name)>(#name)

  bool openStream() {
    AAudioStreamBuilder* b = nullptr;
    if (AAUDIO(AAudio_createStreamBuilder)(&b)) return false;
    AAUDIO(AAudioStreamBuilder_setFormat)(b, AAUDIO_FORMAT_PCM_FLOAT);
    AAUDIO(AAudioStreamBuilder_setChannelCount)(b, 2);
    AAUDIO(AAudioStreamBuilder_setSampleRate)(b, int32_t(ring_.rate));  // AAudio converts to the rate of the phone
    AAUDIO(AAudioStreamBuilder_setPerformanceMode)(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAUDIO(AAudioStreamBuilder_setUsage)(b, AAUDIO_USAGE_GAME);
    AAUDIO(AAudioStreamBuilder_setDataCallback)(b, [](AAudioStream*, void* self, void* out, int32_t frames) -> aaudio_data_callback_result_t {
      take(static_cast<Player*>(self)->ring_, static_cast<float*>(out), uint32_t(frames));
      return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }, this);
    // Headphones came or went. A stream must not be closed on this thread.
    AAUDIO(AAudioStreamBuilder_setErrorCallback)(b, [](AAudioStream*, void* self, aaudio_result_t) { static_cast<Player*>(self)->reopen(); }, this);
    const bool ok = !AAUDIO(AAudioStreamBuilder_openStream)(b, &stream_);
    AAUDIO(AAudioStreamBuilder_delete)(b);
    if (!ok) return stream_ = nullptr, false;
    const int32_t burst = AAUDIO(AAudioStream_getFramesPerBurst)(stream_);
    AAUDIO(AAudioStream_setBufferSizeInFrames)(stream_, burst * 2);
    ring_.latency = uint32_t(burst * 2);
    return !AAUDIO(AAudioStream_requestStart)(stream_);
  }
  void closeStream() {
    if (stream_) AAUDIO(AAudioStream_close)(stream_);
    stream_ = nullptr;
  }
  void reopen() {
    std::lock_guard lock(busy_);
    if (helper_.joinable()) helper_.join();
    helper_ = std::thread([this] {
      closeStream();
      while (!closing_ && !openStream()) { closeStream(); usleep(200000); }
    });
  }

  SoundRing& ring_;
  AAudioStream* stream_ = nullptr;
  std::mutex busy_;
  std::thread helper_;
  std::atomic<bool> closing_ = false;
};
#else
class Player {
 public:
  explicit Player(SoundRing& r) : ring_(r) {
    if (const char* path = getenv("MONARCH_SOUND")) file_ = fopen(path, "we");  // raw stereo, 32-bit floats
    thread_ = std::thread([this] { run(); });
  }
  ~Player() {
    closing_ = true;
    thread_.join();
    if (file_) fclose(file_);
  }

 private:
  void run() {
    timespec next;
    clock_gettime(CLOCK_MONOTONIC, &next);
    std::vector<float> out(ring_.rate / 100 * 2);
    while (!closing_) {
      const uint32_t n = take(ring_, out.data(), uint32_t(out.size() / 2));
      if (file_) fwrite(out.data(), 8, n, file_), fflush(file_);
      next.tv_nsec += 10'000'000;
      if (next.tv_nsec >= 1'000'000'000) next.tv_nsec -= 1'000'000'000, next.tv_sec++;
      clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr);
    }
  }

  SoundRing& ring_;
  FILE* file_ = nullptr;
  std::atomic<bool> closing_ = false;
  std::thread thread_;
};
#endif

struct Sound { std::vector<uint8_t> data; std::unique_ptr<Player> player; };
std::mutex g_busy;
std::unordered_map<SoundRing*, Sound> g_sounds;

uint64_t onCall(uint32_t function, const uint64_t* a) {
  auto* ring = reinterpret_cast<SoundRing*>(a[0]);
  std::lock_guard lock(g_busy);
  g_sounds.erase(ring);
  if (function != SOUND_OPEN) return 0;
  Sound& s = g_sounds[ring];
  s.data.resize(size_t(ring->size) * ring->channels * sampleBytes(ring->format));
  ring->data = s.data.data();
  try {
    s.player = std::make_unique<Player>(*ring);
  } catch (int error) {
    g_sounds.erase(ring);
    return uint64_t(-error);
  }
  return 0;
}

const bool g_registered = (g_bridges[kSoundBridge] = onCall, true);

}  // namespace

void monarch_pause_sound(bool on) { g_paused = on; }
