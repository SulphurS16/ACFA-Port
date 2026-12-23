// Host audio output on SDL3 (Linux): an audio stream to the default playback device, 48 kHz float
// stereo, converted by SDL to the device's format.
#include "runtime/audio/audio_out.h"

#include <SDL3/SDL.h>

#include "runtime/log.h"

namespace rt::audio {
namespace {

constexpr u32 kBytesPerFrame = 8;
constexpr u32 kBufferFrames = 4800;  // 100 ms, the size of the WASAPI device buffer (audio_out.cpp)

SDL_AudioStream* g_stream = nullptr;

}  // namespace

bool out_init() {
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    LOG_W("audio", "SDL audio unavailable (%s); audio output disabled", SDL_GetError());
    return false;
  }
  const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, 48000};
  g_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (!g_stream) {
    LOG_W("audio", "no audio output device (%s); audio output disabled", SDL_GetError());
    return false;
  }
  SDL_ResumeAudioStreamDevice(g_stream);
  LOG_I("audio", "SDL output (%s): 48 kHz float stereo, buffer %u frames", SDL_GetCurrentAudioDriver(), kBufferFrames);
  return true;
}

bool out_available() { return g_stream != nullptr; }

u32 out_queued_frames() {
  if (!g_stream) return 0;
  int bytes = SDL_GetAudioStreamQueued(g_stream);
  return bytes > 0 ? u32(bytes) / kBytesPerFrame : 0;
}

void out_write(const float* stereo, u32 frames) {
  if (!g_stream) return;
  if (out_queued_frames() + frames > kBufferFrames) return;  // full: drop (should not happen with pacing)
  SDL_PutAudioStreamData(g_stream, stereo, int(frames * kBytesPerFrame));
}

}  // namespace rt::audio
