// The x86-64 half of the sound bridge: a libasound.so.2 for the program. Nearly
// every Linux game reaches ALSA in the end, by itself or through SDL or OpenAL.
// There is one device, "default", which only plays. Like bridge/vulkan/guest.c
// this library is recompiled like every other one.
#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "ring.h"

#define EXPORT __attribute__((visibility("default")))
#define GET(p) __atomic_load_n(&(p), __ATOMIC_ACQUIRE)
#define SET(p, v) __atomic_store_n(&(p), v, __ATOMIC_RELEASE)

typedef unsigned long Frames;
typedef long SignedFrames;
enum { MMAP_INTERLEAVED = 0, RW_INTERLEAVED = 3 };                       // SND_PCM_ACCESS_*
enum { OPEN = 0, SETUP, PREPARED, RUNNING, XRUN, DRAINING, PAUSED };     // SND_PCM_STATE_*
enum { NONBLOCK = 1 };
enum { MIN_RATE = 4000, MAX_RATE = 192000, MAX_CHANNELS = 8, MIN_PERIOD = 32, MAX_SIZE = 1 << 17 };

// 0: the program has not chosen yet.
typedef struct { int access; unsigned format, channels, rate; Frames period, size, sizeMin; } HwParams;
typedef struct { Frames start, stop, available; } SwParams;
typedef struct { const void* area; unsigned first, step; } Area;  // snd_pcm_channel_area_t, counts bits
typedef struct { int device, subdevice, stream; } Info;
typedef struct {
  SoundRing ring;
  HwParams hw;
  SwParams sw;
  int state, nonblock;
  Area areas[MAX_CHANNELS];
} Pcm;

static long bridge(uint32_t function, uint64_t argument) {
  long result = 0x4d020000u | function;
  uint64_t arguments[] = {argument};
  __asm__ volatile("syscall" : "+a"(result) : "D"(arguments) : "rcx", "r11", "memory");
  return result;
}

// ---- the ring

static unsigned sampleBytes(unsigned format) { return format == SOUND_U8 ? 1 : format == SOUND_S16 ? 2 : format == SOUND_S32 || format == SOUND_FLOAT ? 4 : 0; }
static unsigned frameBytes(const Pcm* p) { return sampleBytes(p->hw.format) * p->hw.channels; }
static Frames waiting(const Pcm* p) {
  uint64_t played = GET(p->ring.played);
  if (played < p->ring.dropped) played = p->ring.dropped;
  return p->ring.written - played;
}
static Frames space(const Pcm* p) { return p->ring.size - waiting(p); }
static void run(Pcm* p) { p->state = RUNNING; SET(p->ring.running, 1); }
static void stop(Pcm* p, int state) { p->state = state; SET(p->ring.running, 0); }

// Until `frames` fit in, 0: until everything was played. False: the time is over.
static int waitFor(Pcm* p, Frames frames, int milliseconds) {
  struct timespec now, end;
  clock_gettime(CLOCK_MONOTONIC, &end);
  long ns = end.tv_nsec + milliseconds % 1000 * 1000000L;
  end.tv_sec += milliseconds / 1000 + ns / 1000000000;
  end.tv_nsec = ns % 1000000000;
  for (;;) {
    uint32_t turn = GET(p->ring.turn);
    if (frames ? space(p) >= frames : !waiting(p)) return 1;
    struct timespec left = {0, 0};
    if (milliseconds >= 0) {
      clock_gettime(CLOCK_MONOTONIC, &now);
      long rest = (end.tv_sec - now.tv_sec) * 1000000000 + end.tv_nsec - now.tv_nsec;
      if (rest <= 0) return 0;
      left.tv_sec = rest / 1000000000;
      left.tv_nsec = rest % 1000000000;
    }
    syscall(SYS_futex, &p->ring.turn, FUTEX_WAIT_PRIVATE, turn, milliseconds < 0 ? NULL : &left, NULL, 0);
  }
}

static void commit(Pcm* p, Frames frames) {
  SET(p->ring.written, p->ring.written + frames);
  if (p->state == PREPARED && waiting(p) >= p->sw.start) run(p);
}

EXPORT SignedFrames snd_pcm_writei(Pcm* p, const void* from, Frames frames) {
  if (p->state != PREPARED && p->state != RUNNING) return p->state == XRUN ? -EPIPE : -EBADFD;
  const unsigned bytes = frameBytes(p);
  for (Frames done = 0;;) {
    Frames n = space(p), at = p->ring.written % p->ring.size;
    if (n > frames - done) n = frames - done;
    if (n > p->ring.size - at) n = p->ring.size - at;
    memcpy(p->ring.data + at * bytes, (const uint8_t*)from + done * bytes, n * bytes);
    commit(p, n);
    done += n;
    if (done == frames) return (SignedFrames)done;
    if (space(p)) continue;
    if (p->nonblock) return done ? (SignedFrames)done : -EAGAIN;
    if (p->state != RUNNING) run(p);  // it can only go on when something is played
    waitFor(p, p->ring.period < frames - done ? p->ring.period : frames - done, -1);
  }
}
EXPORT int snd_pcm_mmap_begin(Pcm* p, const Area** areas, Frames* offset, Frames* frames) {
  Frames n = space(p);
  *offset = p->ring.written % p->ring.size;
  *areas = p->areas;
  if (*frames > n) *frames = n;
  if (*frames > p->ring.size - *offset) *frames = p->ring.size - *offset;
  return 0;
}
EXPORT SignedFrames snd_pcm_mmap_commit(Pcm* p, Frames offset, Frames frames) {
  (void)offset;
  commit(p, frames);
  return (SignedFrames)frames;
}
EXPORT SignedFrames snd_pcm_mmap_writei(Pcm* p, const void* from, Frames frames) { return snd_pcm_writei(p, from, frames); }
EXPORT SignedFrames snd_pcm_readi(Pcm* p, void* to, Frames frames) { return (void)p, (void)to, (void)frames, -EBADFD; }

EXPORT SignedFrames snd_pcm_avail_update(Pcm* p) { return p->state < PREPARED ? -EBADFD : (SignedFrames)space(p); }
EXPORT SignedFrames snd_pcm_avail(Pcm* p) { return snd_pcm_avail_update(p); }
EXPORT int snd_pcm_delay(Pcm* p, SignedFrames* delay) {
  if (p->state < PREPARED) return -EBADFD;
  *delay = (SignedFrames)(waiting(p) + p->ring.latency);
  return 0;
}
EXPORT int snd_pcm_avail_delay(Pcm* p, SignedFrames* available, SignedFrames* delay) {
  *available = snd_pcm_avail_update(p);
  return snd_pcm_delay(p, delay);
}
EXPORT int snd_pcm_wait(Pcm* p, int milliseconds) {
  if (p->state < PREPARED) return -EBADFD;
  return waitFor(p, p->sw.available, p->state == RUNNING ? milliseconds : milliseconds < 0 ? 100 : milliseconds);
}

// ---- states

EXPORT int snd_pcm_state(Pcm* p) { return p->state; }
EXPORT int snd_pcm_prepare(Pcm* p) {
  if (p->state == OPEN) return -EBADFD;
  if (p->state != RUNNING) stop(p, PREPARED);
  return 0;
}
EXPORT int snd_pcm_start(Pcm* p) { return p->state < PREPARED ? -EBADFD : (run(p), 0); }
EXPORT int snd_pcm_drop(Pcm* p) {
  if (p->state == OPEN) return -EBADFD;
  SET(p->ring.dropped, p->ring.written);
  stop(p, SETUP);
  return 0;
}
EXPORT int snd_pcm_reset(Pcm* p) { return p->state == OPEN ? -EBADFD : (SET(p->ring.dropped, p->ring.written), 0); }
EXPORT int snd_pcm_drain(Pcm* p) {
  if (p->state == OPEN) return -EBADFD;
  if (p->state >= PREPARED && waiting(p)) {
    run(p);
    waitFor(p, 0, (int)(waiting(p) * 1000 / p->hw.rate) + 1000);
  }
  stop(p, SETUP);
  return 0;
}
EXPORT int snd_pcm_pause(Pcm* p, int on) {
  if (p->state != (on ? RUNNING : PAUSED)) return -EBADFD;
  if (on) stop(p, PAUSED);
  else run(p);
  return 0;
}
EXPORT int snd_pcm_resume(Pcm* p) { return (void)p, -ENOSYS; }
EXPORT int snd_pcm_recover(Pcm* p, int error, int silent) {
  (void)silent;
  return error == -EINTR ? 0 : error == -EPIPE || error == -ESTRPIPE ? snd_pcm_prepare(p) : error;
}

EXPORT int snd_pcm_open(Pcm** out, const char* name, int stream, int mode) {
  (void)name;
  *out = NULL;
  if (stream) return -ENOENT;  // no recording
  Pcm* p = calloc(1, sizeof *p);
  if (!p) return -ENOMEM;
  p->nonblock = mode & NONBLOCK;
  *out = p;
  return 0;
}
EXPORT int snd_pcm_close(Pcm* p) {
  if (p->state != OPEN) bridge(SOUND_CLOSE, (uint64_t)&p->ring);
  free(p);
  return 0;
}
EXPORT int snd_pcm_nonblock(Pcm* p, int on) { return p->nonblock = on == 1, 0; }
EXPORT SignedFrames snd_pcm_bytes_to_frames(Pcm* p, SignedFrames n) { return n / (SignedFrames)frameBytes(p); }
EXPORT SignedFrames snd_pcm_frames_to_bytes(Pcm* p, SignedFrames n) { return n * (SignedFrames)frameBytes(p); }

// ---- choosing a format

static Frames between(Frames v, Frames low, Frames high) { return v < low ? low : v > high ? high : v; }
static Frames framesIn(uint64_t microseconds, unsigned rate) { return (microseconds * (rate ? rate : 48000) + 500000) / 1000000; }
static unsigned timeOf(Frames frames, unsigned rate) { return (unsigned)(frames * 1000000 / (rate ? rate : 48000)); }

// What stands for the values that were not chosen.
static HwParams filled(HwParams h) {
  if (!h.format) h.format = SOUND_S16;
  if (!h.channels) h.channels = 2;
  if (!h.rate) h.rate = 48000;
  if (!h.size) h.size = h.period ? h.period * 4 : 2048;
  h.size = between(h.size, h.sizeMin > 2 * MIN_PERIOD ? h.sizeMin : 2 * MIN_PERIOD, MAX_SIZE);
  if (!h.period) h.period = h.size / 4;
  h.period = between(h.period, MIN_PERIOD, h.size / 2);
  return h;
}

EXPORT size_t snd_pcm_hw_params_sizeof(void) { return sizeof(HwParams); }
EXPORT int snd_pcm_hw_params_malloc(HwParams** h) { return (*h = calloc(1, sizeof **h)) ? 0 : -ENOMEM; }
EXPORT void snd_pcm_hw_params_free(HwParams* h) { free(h); }
EXPORT void snd_pcm_hw_params_copy(HwParams* to, const HwParams* from) { *to = *from; }
EXPORT int snd_pcm_hw_params_any(Pcm* p, HwParams* h) { return (void)p, *h = (HwParams){.access = RW_INTERLEAVED}, 1; }
EXPORT int snd_pcm_hw_params_current(Pcm* p, HwParams* h) { return p->state == OPEN ? -EBADFD : (*h = p->hw, 0); }

EXPORT int snd_pcm_hw_params_test_access(Pcm* p, HwParams* h, int access) { return (void)p, (void)h, access == MMAP_INTERLEAVED || access == RW_INTERLEAVED ? 0 : -EINVAL; }
EXPORT int snd_pcm_hw_params_test_format(Pcm* p, HwParams* h, int format) { return (void)p, (void)h, format > 0 && sampleBytes((unsigned)format) ? 0 : -EINVAL; }
EXPORT int snd_pcm_hw_params_test_channels(Pcm* p, HwParams* h, unsigned n) { return (void)p, (void)h, n && n <= MAX_CHANNELS ? 0 : -EINVAL; }
EXPORT int snd_pcm_hw_params_test_rate(Pcm* p, HwParams* h, unsigned rate, int direction) { return (void)p, (void)h, (void)direction, rate >= MIN_RATE && rate <= MAX_RATE ? 0 : -EINVAL; }
EXPORT int snd_pcm_hw_params_set_access(Pcm* p, HwParams* h, int access) { int r = snd_pcm_hw_params_test_access(p, h, access); if (!r) h->access = access; return r; }
EXPORT int snd_pcm_hw_params_set_format(Pcm* p, HwParams* h, int format) { int r = snd_pcm_hw_params_test_format(p, h, format); if (!r) h->format = (unsigned)format; return r; }
EXPORT int snd_pcm_hw_params_set_channels(Pcm* p, HwParams* h, unsigned n) { int r = snd_pcm_hw_params_test_channels(p, h, n); if (!r) h->channels = n; return r; }
EXPORT int snd_pcm_hw_params_set_channels_near(Pcm* p, HwParams* h, unsigned* n) { return *n = (unsigned)between(*n, 1, MAX_CHANNELS), snd_pcm_hw_params_set_channels(p, h, *n); }
EXPORT int snd_pcm_hw_params_set_rate(Pcm* p, HwParams* h, unsigned rate, int direction) { int r = snd_pcm_hw_params_test_rate(p, h, rate, direction); if (!r) h->rate = rate; return r; }
EXPORT int snd_pcm_hw_params_set_rate_near(Pcm* p, HwParams* h, unsigned* rate, int* direction) {
  if (direction) *direction = 0;
  return *rate = (unsigned)between(*rate, MIN_RATE, MAX_RATE), snd_pcm_hw_params_set_rate(p, h, *rate, 0);
}
EXPORT int snd_pcm_hw_params_set_rate_resample(Pcm* p, HwParams* h, unsigned on) { return (void)p, (void)h, (void)on, 0; }

EXPORT int snd_pcm_hw_params_set_period_size_near(Pcm* p, HwParams* h, Frames* frames, int* direction) {
  (void)p;
  if (direction) *direction = 0;
  *frames = h->period = between(*frames, MIN_PERIOD, (h->size ? h->size : MAX_SIZE) / 2);
  return 0;
}
EXPORT int snd_pcm_hw_params_set_period_size(Pcm* p, HwParams* h, Frames frames, int direction) {
  Frames got = frames;
  return (void)direction, snd_pcm_hw_params_set_period_size_near(p, h, &got, NULL), got == frames ? 0 : -EINVAL;
}
EXPORT int snd_pcm_hw_params_set_period_time_near(Pcm* p, HwParams* h, unsigned* us, int* direction) {
  Frames frames = framesIn(*us, h->rate);
  int r = snd_pcm_hw_params_set_period_size_near(p, h, &frames, direction);
  *us = timeOf(frames, h->rate);
  return r;
}
EXPORT int snd_pcm_hw_params_set_buffer_size_near(Pcm* p, HwParams* h, Frames* frames) {
  (void)p;
  *frames = h->size = between(*frames, 2 * (h->period ? h->period : MIN_PERIOD), MAX_SIZE);
  return 0;
}
EXPORT int snd_pcm_hw_params_set_buffer_size(Pcm* p, HwParams* h, Frames frames) {
  Frames got = frames;
  return snd_pcm_hw_params_set_buffer_size_near(p, h, &got), got == frames ? 0 : -EINVAL;
}
EXPORT int snd_pcm_hw_params_set_buffer_size_min(Pcm* p, HwParams* h, Frames* frames) { return (void)p, *frames = h->sizeMin = between(*frames, 2 * MIN_PERIOD, MAX_SIZE), 0; }
EXPORT int snd_pcm_hw_params_set_buffer_time_near(Pcm* p, HwParams* h, unsigned* us, int* direction) {
  if (direction) *direction = 0;
  Frames frames = framesIn(*us, h->rate);
  int r = snd_pcm_hw_params_set_buffer_size_near(p, h, &frames);
  *us = timeOf(frames, h->rate);
  return r;
}
EXPORT int snd_pcm_hw_params_set_periods_near(Pcm* p, HwParams* h, unsigned* periods, int* direction) {
  (void)p;
  if (direction) *direction = 0;
  HwParams all = filled(*h);
  *periods = (unsigned)between(*periods, 2, MAX_SIZE / all.period);
  h->period = all.period;
  h->size = all.period * *periods;
  return 0;
}
EXPORT int snd_pcm_hw_params_set_periods(Pcm* p, HwParams* h, unsigned periods, int direction) { return (void)direction, periods < 2 ? -EINVAL : snd_pcm_hw_params_set_periods_near(p, h, &periods, NULL); }
EXPORT int snd_pcm_hw_params_set_periods_min(Pcm* p, HwParams* h, unsigned* periods, int* direction) {
  (void)p, (void)direction;
  if (*periods < 2) *periods = 2;
  if (h->size && h->period && h->size < h->period * *periods) h->size = h->period * *periods;
  return 0;
}
EXPORT int snd_pcm_hw_params_set_periods_first(Pcm* p, HwParams* h, unsigned* periods, int* direction) { return *periods = 2, snd_pcm_hw_params_set_periods_near(p, h, periods, direction); }

EXPORT int snd_pcm_hw_params_get_access(const HwParams* h, int* v) { return *v = h->access, 0; }
EXPORT int snd_pcm_hw_params_get_format(const HwParams* h, int* v) { return *v = (int)filled(*h).format, 0; }
EXPORT int snd_pcm_hw_params_get_channels(const HwParams* h, unsigned* v) { return *v = filled(*h).channels, 0; }
EXPORT int snd_pcm_hw_params_get_channels_min(const HwParams* h, unsigned* v) { return *v = h->channels ? h->channels : 1, 0; }
EXPORT int snd_pcm_hw_params_get_channels_max(const HwParams* h, unsigned* v) { return *v = h->channels ? h->channels : MAX_CHANNELS, 0; }
#define WITHOUT_DIRECTION (direction ? *direction = 0 : 0)
EXPORT int snd_pcm_hw_params_get_rate(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = filled(*h).rate, 0; }
EXPORT int snd_pcm_hw_params_get_rate_min(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = h->rate ? h->rate : MIN_RATE, 0; }
EXPORT int snd_pcm_hw_params_get_rate_max(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = h->rate ? h->rate : MAX_RATE, 0; }
EXPORT int snd_pcm_hw_params_get_period_size(const HwParams* h, Frames* v, int* direction) { return WITHOUT_DIRECTION, *v = filled(*h).period, 0; }
EXPORT int snd_pcm_hw_params_get_period_size_min(const HwParams* h, Frames* v, int* direction) { return WITHOUT_DIRECTION, *v = h->period ? h->period : MIN_PERIOD, 0; }
EXPORT int snd_pcm_hw_params_get_period_size_max(const HwParams* h, Frames* v, int* direction) { return WITHOUT_DIRECTION, *v = h->period ? h->period : (h->size ? h->size : MAX_SIZE) / 2, 0; }
EXPORT int snd_pcm_hw_params_get_period_time(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = timeOf(filled(*h).period, h->rate), 0; }
EXPORT int snd_pcm_hw_params_get_period_time_min(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = timeOf(MIN_PERIOD, h->rate), 0; }
EXPORT int snd_pcm_hw_params_get_period_time_max(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = timeOf(MAX_SIZE / 2, h->rate), 0; }
EXPORT int snd_pcm_hw_params_get_periods(const HwParams* h, unsigned* v, int* direction) { HwParams all = filled(*h); return WITHOUT_DIRECTION, *v = (unsigned)(all.size / all.period), 0; }
EXPORT int snd_pcm_hw_params_get_buffer_size(const HwParams* h, Frames* v) { return *v = filled(*h).size, 0; }
EXPORT int snd_pcm_hw_params_get_buffer_size_min(const HwParams* h, Frames* v) { return *v = h->size ? h->size : 2 * MIN_PERIOD, 0; }
EXPORT int snd_pcm_hw_params_get_buffer_size_max(const HwParams* h, Frames* v) { return *v = h->size ? h->size : MAX_SIZE, 0; }
EXPORT int snd_pcm_hw_params_get_buffer_time(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = timeOf(filled(*h).size, h->rate), 0; }
EXPORT int snd_pcm_hw_params_get_buffer_time_min(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = timeOf(2 * MIN_PERIOD, h->rate), 0; }
EXPORT int snd_pcm_hw_params_get_buffer_time_max(const HwParams* h, unsigned* v, int* direction) { return WITHOUT_DIRECTION, *v = timeOf(MAX_SIZE, h->rate), 0; }
EXPORT int snd_pcm_hw_params_can_pause(const HwParams* h) { return (void)h, 1; }

EXPORT int snd_pcm_hw_params(Pcm* p, HwParams* h) {
  if (p->state > PREPARED) return -EBADFD;
  if (p->state != OPEN) bridge(SOUND_CLOSE, (uint64_t)&p->ring);
  *h = p->hw = filled(*h);
  p->ring = (SoundRing){.format = h->format, .channels = h->channels, .rate = h->rate, .period = (uint32_t)h->period, .size = (uint32_t)h->size};
  int error = (int)bridge(SOUND_OPEN, (uint64_t)&p->ring);
  p->state = error ? OPEN : PREPARED;
  p->sw = (SwParams){.start = 1, .stop = h->size, .available = h->period};
  for (unsigned c = 0; c < h->channels; c++) p->areas[c] = (Area){p->ring.data, c * sampleBytes(h->format) * 8, frameBytes(p) * 8};
  return error;
}
EXPORT int snd_pcm_hw_free(Pcm* p) {
  if (p->state != OPEN) bridge(SOUND_CLOSE, (uint64_t)&p->ring);
  p->state = OPEN;
  return 0;
}
EXPORT int snd_pcm_set_params(Pcm* p, int format, int access, unsigned channels, unsigned rate, int resample, unsigned latency) {
  (void)resample;
  HwParams h;
  int r;
  snd_pcm_hw_params_any(p, &h);
  if ((r = snd_pcm_hw_params_set_access(p, &h, access)) || (r = snd_pcm_hw_params_set_format(p, &h, format)) || (r = snd_pcm_hw_params_set_channels(p, &h, channels)) || (r = snd_pcm_hw_params_set_rate(p, &h, rate, 0))) return r;
  snd_pcm_hw_params_set_buffer_time_near(p, &h, &latency, NULL);
  return snd_pcm_hw_params(p, &h);
}
EXPORT int snd_pcm_get_params(Pcm* p, Frames* size, Frames* period) { return *size = p->hw.size, *period = p->hw.period, 0; }

EXPORT size_t snd_pcm_sw_params_sizeof(void) { return sizeof(SwParams); }
EXPORT int snd_pcm_sw_params_malloc(SwParams** s) { return (*s = calloc(1, sizeof **s)) ? 0 : -ENOMEM; }
EXPORT void snd_pcm_sw_params_free(SwParams* s) { free(s); }
EXPORT int snd_pcm_sw_params_current(Pcm* p, SwParams* s) { return *s = p->sw, 0; }
EXPORT int snd_pcm_sw_params(Pcm* p, SwParams* s) { return p->sw = *s, 0; }
EXPORT int snd_pcm_sw_params_set_start_threshold(Pcm* p, SwParams* s, Frames v) { return (void)p, s->start = v, 0; }
EXPORT int snd_pcm_sw_params_set_stop_threshold(Pcm* p, SwParams* s, Frames v) { return (void)p, s->stop = v, 0; }  // an empty buffer sounds like silence and is no error
EXPORT int snd_pcm_sw_params_set_silence_threshold(Pcm* p, SwParams* s, Frames v) { return (void)p, (void)s, (void)v, 0; }
EXPORT int snd_pcm_sw_params_set_silence_size(Pcm* p, SwParams* s, Frames v) { return (void)p, (void)s, (void)v, 0; }
EXPORT int snd_pcm_sw_params_set_avail_min(Pcm* p, SwParams* s, Frames v) { return s->available = between(v, 1, p->hw.size ? p->hw.size : MAX_SIZE), 0; }
EXPORT int snd_pcm_sw_params_get_boundary(const SwParams* s, Frames* v) { return (void)s, *v = (Frames)1 << 62, 0; }

// ---- names

EXPORT const char* snd_strerror(int error) { return strerror(abs(error)); }
EXPORT const char* snd_asoundlib_version(void) { return "1.2.11"; }
EXPORT int snd_lib_error_set_handler(void* handler) { return (void)handler, 0; }
EXPORT int snd_config_update_free_global(void) { return 0; }
EXPORT int snd_pcm_format_physical_width(int format) { unsigned n = format > 0 ? sampleBytes((unsigned)format) : 0; return n ? (int)n * 8 : -EINVAL; }
EXPORT int snd_pcm_format_width(int format) { return snd_pcm_format_physical_width(format); }
EXPORT const char* snd_pcm_format_name(int format) { return format == SOUND_U8 ? "U8" : format == SOUND_S16 ? "S16_LE" : format == SOUND_S32 ? "S32_LE" : format == SOUND_FLOAT ? "FLOAT_LE" : NULL; }
EXPORT const char* snd_pcm_state_name(int state) {
  static const char* const names[] = {"OPEN", "SETUP", "PREPARED", "RUNNING", "XRUN", "DRAINING", "PAUSED"};
  return state >= 0 && state <= PAUSED ? names[state] : "?";
}
EXPORT const char* snd_pcm_name(Pcm* p) { return (void)p, "default"; }
EXPORT void* snd_pcm_get_chmap(Pcm* p) { return (void)p, NULL; }
EXPORT int snd_pcm_chmap_print(const void* map, size_t size, char* out) { return (void)map, size ? *out = 0 : 0, 0; }
// No list of devices and no cards: programs then use "default".
EXPORT int snd_device_name_hint(int card, const char* kind, void*** hints) { return (void)card, (void)kind, *hints = NULL, -ENOENT; }
EXPORT char* snd_device_name_get_hint(const void* hint, const char* id) { return (void)hint, (void)id, NULL; }
EXPORT int snd_device_name_free_hint(void** hints) { return (void)hints, 0; }
EXPORT int snd_card_next(int* card) { return *card = -1, 0; }
EXPORT int snd_card_get_name(int card, char** name) { return (void)card, *name = NULL, -ENODEV; }
EXPORT int snd_ctl_open(void** control, const char* name, int mode) { return (void)name, (void)mode, *control = NULL, -ENODEV; }
EXPORT int snd_ctl_close(void* control) { return (void)control, 0; }
EXPORT int snd_ctl_card_info(void* control, Info* info) { return (void)control, (void)info, -ENODEV; }
EXPORT int snd_ctl_pcm_next_device(void* control, int* device) { return (void)control, *device = -1, 0; }
EXPORT int snd_ctl_pcm_info(void* control, Info* info) { return (void)control, (void)info, -ENODEV; }
EXPORT size_t snd_ctl_card_info_sizeof(void) { return sizeof(Info); }
EXPORT int snd_ctl_card_info_malloc(Info** info) { return (*info = calloc(1, sizeof **info)) ? 0 : -ENOMEM; }
EXPORT void snd_ctl_card_info_free(Info* info) { free(info); }
EXPORT const char* snd_ctl_card_info_get_name(const Info* info) { return (void)info, "default"; }
EXPORT const char* snd_ctl_card_info_get_id(const Info* info) { return (void)info, "default"; }
EXPORT size_t snd_pcm_info_sizeof(void) { return sizeof(Info); }
EXPORT int snd_pcm_info_malloc(Info** info) { return (*info = calloc(1, sizeof **info)) ? 0 : -ENOMEM; }
EXPORT void snd_pcm_info_free(Info* info) { free(info); }
EXPORT int snd_pcm_info(Pcm* p, Info* info) { return (void)p, (void)info, 0; }
EXPORT void snd_pcm_info_set_device(Info* info, unsigned v) { info->device = (int)v; }
EXPORT void snd_pcm_info_set_subdevice(Info* info, unsigned v) { info->subdevice = (int)v; }
EXPORT void snd_pcm_info_set_stream(Info* info, int v) { info->stream = v; }
EXPORT const char* snd_pcm_info_get_name(const Info* info) { return (void)info, "default"; }

// Everything else in ALSA: mixers, MIDI, timers. A library that names a function
// has to find it, or it does not load. Opening such a device fails, so programs
// go no further. The sizes are asked for before that.
static int absent(void) { return -ENODEV; }
static size_t anySize(void) { return 1024; }
#define ABSENT(name) EXPORT int name(void) __attribute__((alias("absent")));
#define ANY_SIZE(name) EXPORT size_t name(void) __attribute__((alias("anySize")));
#include "other_functions.inc"
