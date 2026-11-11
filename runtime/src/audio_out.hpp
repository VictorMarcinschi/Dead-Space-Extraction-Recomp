// Host audio output (WASAPI shared mode, 48 kHz stereo float; Windows converts to the device's
// format). Used by cellAudio's mixer thread, which also takes its block clock from it.
#pragma once
#include <rfom/runtime.hpp>

namespace rfom::hle::audio_out {

// Frames of silence queued ahead on a (re)opened device: the mixer clock trims its period to keep
// this much queued, so a freshly opened device starts at the clock's working point.
// RFOM_AUDIO_QUEUE_MS (default 25, 10-200): every millisecond here is a millisecond the sound
// trails the picture (lip-sync in cinematics; 50 ms before 2026-10-28). The shared-mode engine
// takes 10 ms bursts, so below ~15 ms the device can run dry.
u32 queue_frames();

// Opens the render device (RFOM_AUDIO_DEVICE=<name substring>, else the default, which the
// output then follows across default-device changes; see audio_out_wasapi.cpp); false without
// one (or when muted: headless runs and RFOM_MUTE=1). Call from the mixer thread.
bool open();
u32 queued_frames();                          // frames written but not yet played (also services device changes)
void write(const float* stereo, u32 frames);  // interleaved L R
void close();

} // namespace rfom::hle::audio_out
