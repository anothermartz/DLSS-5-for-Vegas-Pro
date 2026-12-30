#pragma once
#include <stdint.h>
#include <string>
enum NrFormat : int { NR_RGBA8 = 0, NR_RGBA16 = 1, NR_RGBA32F = 2 };
constexpr int kNrMaxPasses = 10;  // also the highest intensity
// Plain C layout: the test harness fills the same struct through ctypes.
struct NrFrame {
  int32_t width, height, format, reset;
  uint64_t session;        // one per effect instance
  double frame;            // time in frames; small forward steps keep DLSS history
  const void* src; int64_t srcPitch;   // first row = top of picture; pitch may be negative
  void* dst; int64_t dstPitch;
  int32_t motion;          // 0 off, 1 fast, 2 balanced, 3 best
  int32_t preset, style, autoMask, uiCorrection, linearLight, view;
  int32_t lessLag;         // with several passes, let only one of them remember earlier frames
  int32_t sameLook;        // run DLSS 5 at 1080p size whatever the picture size, so the result is equally strong at all of them
  int32_t saveMemory;      // keep only the pass that is running on the GPU, even while there is room for more
  float intensity;         // full passes plus the strength of the last one, 0 to kNrMaxPasses: 2.5 means two full passes and one at 0.5
  float localStructure, localTone, skin, globalTone;
  float detail, color, hlStart, hlEnd, hlMix;
  const float* depth;      // test hook: tightly packed width*height, or null
};
struct NrTimings { float copyIn, submit, wait, copyOut, gpuPrep, gpuMotion, gpuNeural, gpuFinish; int32_t usedMotion, reset; };
bool NrRender(const NrFrame& f, const std::wstring& runtimeDir, NrTimings* t);
void NrReleaseSession(uint64_t id);
void NrShutdown();
void NrLog(const char* fmt, ...);
std::wstring NrRuntimeDir();
