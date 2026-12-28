// What the two halves of the sound bridge share. The memory belongs to the host
// half; the program writes sound into it and the player of the phone takes it
// out, without a call to the other side and without a lock.
#pragma once
#include <stdint.h>

enum { SOUND_OPEN = 0, SOUND_CLOSE };                      // functions of the bridge
enum { SOUND_U8 = 1, SOUND_S16 = 2, SOUND_S32 = 10, SOUND_FLOAT = 14 };  // SND_PCM_FORMAT_* of ALSA

typedef struct {
  // Set by the program before SOUND_OPEN.
  uint32_t format, channels, rate;
  uint32_t period, size;  // frames
  // Set by SOUND_OPEN.
  uint8_t* data;          // size * bytes of a frame
  uint32_t latency;       // frames that are on their way from here to the ear
  // Both counters only grow. Places in `data` are the counters modulo `size`.
  uint64_t written;       // frames, by the program
  uint64_t dropped;       // by the program: frames before this one are not to be played any more
  uint64_t played;        // by the player
  uint32_t running;       // by the program
  uint32_t turn;          // futex: changes whenever the player has taken something
} SoundRing;

#ifdef __cplusplus
// While the app is not visible: nothing is taken out of any ring, so programs wait.
void monarch_pause_sound(bool on);
#endif
