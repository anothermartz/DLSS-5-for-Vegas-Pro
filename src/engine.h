#pragma once
#include <stdint.h>
#include <string>
enum NrFormat : int { NR_RGBA8 = 0, NR_RGBA16 = 1, NR_RGBA32F = 2 };
constexpr int kNrMaxPasses = 4;
// Plain C layout: the test harness fills the same struct through ctypes.
struct NrFrame {
  int32_t width, height, format, reset;
  uint64_t session;        // one per effect instance
  double frame;            // time in frames; small forward steps keep DLSS history
  const void* src; int64_t srcPitch;   // first row = top of picture; pitch may be negative
  void* dst; int64_t dstPitch;
  int32_t motion;          // 0 off, 1 fast, 2 balanced, 3 best
  int32_t preset, style, autoMask, uiCorrection, linearLight, view;
  float intensity, localStructure, localTone, skin, globalTone;
  float detail, color, hlStart, hlEnd, hlMix;
  int32_t passes;          // how many times DLSS 5 runs on each frame, 1 to kNrMaxPasses
  const float* depth;      // test hook: tightly packed width*height, or null
};
struct NrTimings { float copyIn, submit, wait, copyOut, gpuPrep, gpuMotion, gpuNeural, gpuFinish; int32_t usedMotion, reset; };
bool NrRender(const NrFrame& f, const std::wstring& runtimeDir, NrTimings* t);
void NrReleaseSession(uint64_t id);
void NrShutdown();
void NrLog(const char* fmt, ...);
std::wstring NrRuntimeDir();
