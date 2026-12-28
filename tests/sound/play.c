// Plays a tone through ALSA in the ways games do it.
// Usage: play write|map <file>. Writes to the file what the player has to get, as stereo floats.
#include <alsa/asoundlib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(call) do { int r = (int)(call); if (r < 0) { printf("%s: %s\n", #call, snd_strerror(r)); exit(1); } } while (0)

static FILE* expected;
static float tone(int frame, int channel) { return (float)(0.5 * sin(frame * (channel ? 0.05 : 0.03))); }

static snd_pcm_t* start(snd_pcm_access_t access, snd_pcm_format_t format, unsigned channels, unsigned rate, snd_pcm_uframes_t period) {
  snd_pcm_t* pcm;
  snd_pcm_hw_params_t* hw;
  snd_pcm_sw_params_t* sw;
  snd_pcm_hw_params_alloca(&hw);
  snd_pcm_sw_params_alloca(&sw);
  CHECK(snd_pcm_open(&pcm, "default", SND_PCM_STREAM_PLAYBACK, 0));
  CHECK(snd_pcm_hw_params_any(pcm, hw));
  CHECK(snd_pcm_hw_params_set_access(pcm, hw, access));
  CHECK(snd_pcm_hw_params_set_format(pcm, hw, format));
  CHECK(snd_pcm_hw_params_set_channels(pcm, hw, channels));
  CHECK(snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL));
  CHECK(snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL));
  unsigned periods = 2;
  CHECK(snd_pcm_hw_params_set_periods_near(pcm, hw, &periods, NULL));
  CHECK(snd_pcm_hw_params(pcm, hw));
  snd_pcm_uframes_t size;
  CHECK(snd_pcm_hw_params_get_buffer_size(hw, &size));
  CHECK(snd_pcm_hw_params_get_period_size(hw, &period, NULL));
  CHECK(snd_pcm_sw_params_current(pcm, sw));
  CHECK(snd_pcm_sw_params_set_start_threshold(pcm, sw, size));
  CHECK(snd_pcm_sw_params(pcm, sw));
  printf("%u channels, %u Hz, %s: %lu frames, periods of %lu\n", channels, rate, snd_pcm_format_name(format), size, period);
  return pcm;
}

// Like SDL: waits in writei.
static void writeWhole(int frames) {
  snd_pcm_t* pcm = start(SND_PCM_ACCESS_RW_INTERLEAVED, SND_PCM_FORMAT_S16_LE, 2, 48000, 512);
  short* data = malloc((size_t)frames * 4);
  for (int i = 0; i < frames * 2; i++) {
    data[i] = (short)lrintf(tone(i / 2, i % 2) * 32767);
    float heard = data[i] / 32768.f;
    fwrite(&heard, 4, 1, expected);
  }
  for (int at = 0; at < frames;) {
    snd_pcm_sframes_t n = snd_pcm_writei(pcm, data + at * 2, (snd_pcm_uframes_t)(frames - at < 700 ? frames - at : 700));
    if (n < 0) n = snd_pcm_recover(pcm, (int)n, 1);
    CHECK(n);
    at += (int)n;
  }
  CHECK(snd_pcm_drain(pcm));
  CHECK(snd_pcm_close(pcm));
  free(data);
}

// Like OpenAL: writes into the buffer of the device.
static void writeMapped(int frames) {
  snd_pcm_t* pcm = start(SND_PCM_ACCESS_MMAP_INTERLEAVED, SND_PCM_FORMAT_FLOAT_LE, 2, 44100, 441);
  for (int at = 0; at < frames;) {
    snd_pcm_sframes_t space = snd_pcm_avail_update(pcm);
    CHECK(space);
    if (space < 441) {
      if (snd_pcm_state(pcm) != SND_PCM_STATE_RUNNING) CHECK(snd_pcm_start(pcm));
      CHECK(snd_pcm_wait(pcm, 1000));
      continue;
    }
    const snd_pcm_channel_area_t* areas;
    snd_pcm_uframes_t offset, n = (snd_pcm_uframes_t)(frames - at < space ? frames - at : space);
    CHECK(snd_pcm_mmap_begin(pcm, &areas, &offset, &n));
    for (unsigned c = 0; c < 2; c++) for (snd_pcm_uframes_t i = 0; i < n; i++)
      *(float*)((char*)areas[c].addr + (areas[c].first + (offset + i) * areas[c].step) / 8) = tone(at + (int)i, (int)c);
    for (int i = 0; i < (int)n * 2; i++) {
      float heard = tone(at + i / 2, i % 2);
      fwrite(&heard, 4, 1, expected);
    }
    CHECK(snd_pcm_mmap_commit(pcm, offset, n));
    at += (int)n;
  }
  CHECK(snd_pcm_drain(pcm));
  CHECK(snd_pcm_close(pcm));
}

int main(int argc, char** argv) {
  if (argc != 3 || !(expected = fopen(argv[2], "wb"))) return 2;
  if (argv[1][0] == 'm') writeMapped(44100 / 2);
  else writeWhole(48000 / 2);
  return fclose(expected) != 0;
}
