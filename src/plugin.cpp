// OpenFX layer: describes the controls and hands each frame's memory straight to the GPU engine.
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include "engine.h"
#include "ofxImageEffect.h"
#include "ofxMultiThread.h"
#include "ofxParam.h"

static OfxHost* gHost; static const OfxImageEffectSuiteV1* gFx; static const OfxPropertySuiteV1* gProp; static const OfxParameterSuiteV1* gParam;

enum Id { VIEW, MODEL, PASSES, STRENGTH, INTENSITY, STYLE, COLOR, STRUCTURE, TONE, AUTOMASK, SKIN, MOTION, LESS_LAG, SAME_LOOK, SAVE_MEMORY, HL_ON, HL_START, HL_SOFT, HL_MIX, LINEAR, COUNT };
struct Def { const char *name, *label, *type, *hint; double def, lo, hi; const char* choices[kNrMaxPasses]; };
static const Def kDefs[COUNT] = {
  {"view", "View", kOfxParamTypeChoice, "What to show.", 0, 0, 0, {"Final", "Source", "Motion map", "Protected highlights"}},
  {"model", "Model", kOfxParamTypeChoice, "Latest is faster. Original looks a bit stronger.", 0, 0, 0, {"Latest (310.9.16)", "Original (310.8.0)"}},
  {"passes", "Passes", kOfxParamTypeChoice, "Times DLSS 5 runs per frame. More is stronger but slower.", 0, 0, 0, {"1", "2", "3", "4", "5", "6", "7", "8", "9", "10"}},
  {"strength", "Strength", kOfxParamTypeDouble, "Mix of the source (0) and the DLSS 5 result (1).", 1, 0, 1},
  {"intensity", "Intensity", kOfxParamTypeDouble, "Strength of the last pass. Earlier passes run in full.", 1, 0, 1},
  {"style", "Style", kOfxParamTypeChoice, "Look built into the model.", 0, 0, 0, {"Default", "Natural", "Cinematic"}},
  {"color", "Colour", kOfxParamTypeDouble, "0 is greyscale, 1 is full colour.", 1, 0, 1},
  {"structure", "Local Structure", kOfxParamTypeDouble, "Added detail. Above 1, Latest gets grainy.", 1, 0, 2},
  {"tone", "Local Tone", kOfxParamTypeDouble, "Strength of lighting changes.", 1, 0, 2},
  {"automask", "Auto Mask", kOfxParamTypeBoolean, "Finds people and treats them separately.", 0},
  {"skin", "Skin Structure", kOfxParamTypeDouble, "Added skin detail. Needs Auto Mask.", 1, 0, 1},
  {"motion", "Motion Estimation", kOfxParamTypeChoice, "Keeps detail steady in motion. Off is slightly faster.", 2, 0, 0, {"Off", "Fast", "Balanced", "Best"}},
  {"lesslag", "Reduce Reflection Lag", kOfxParamTypeBoolean, "Old reflections fade sooner, but the picture flickers more.", 0},
  {"samelook", "Same Look at Any Resolution", kOfxParamTypeBoolean, "Makes 4K and small previews look as strong as 1080p.", 1},
  {"savememory", "Save GPU Memory", kOfxParamTypeBoolean, "Slower. Happens by itself when GPU memory is nearly full.", 0},
  {"hlprotect", "Protect Highlights", kOfxParamTypeBoolean, "Keeps the source in very bright areas.", 1},
  {"hlstart", "Highlight Threshold", kOfxParamTypeDouble, "Brightness where protection begins.", .80, 0, 1},
  {"hlsoft", "Highlight Softness", kOfxParamTypeDouble, "Width of the blend into protected areas.", .15, 0, 1},
  {"hlmix", "Highlight Amount", kOfxParamTypeDouble, "How much of the source returns there.", 1, 0, 1},
  {"linear", "Linear Light Project", kOfxParamTypeBoolean, "Only for 32-bit projects with compositing gamma 1.0.", 0},
};
struct Instance { OfxImageClipHandle src{}, dst{}; OfxParamHandle p[COUNT]{}; uint64_t id = 0; int frames = 0; double fetch = 0, engine = 0; NrTimings sum{}; };
static std::atomic<uint64_t> gNext{1};

static double Ms() { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return c.QuadPart * 1000.0 / f.QuadPart; }
static Instance* Data(OfxImageEffectHandle e) { OfxPropertySetHandle p{}; void* d = nullptr; gFx->getPropertySet(e, &p); gProp->propGetPointer(p, kOfxPropInstanceData, 0, &d); return (Instance*)d; }

static OfxStatus Describe(OfxImageEffectHandle e) {
  OfxPropertySetHandle p{}; gFx->getPropertySet(e, &p);
  for (auto k : {kOfxPropLabel, kOfxPropShortLabel, kOfxPropLongLabel}) gProp->propSetString(p, k, 0, "DLSS 5");
  gProp->propSetString(p, kOfxImageEffectPluginPropGrouping, 0, "DLSS 5"); gProp->propSetString(p, kOfxImageEffectPropSupportedContexts, 0, kOfxImageEffectContextFilter);
  int i = 0; for (auto d : {kOfxBitDepthByte, kOfxBitDepthShort, kOfxBitDepthFloat}) gProp->propSetString(p, kOfxImageEffectPropSupportedPixelDepths, i++, d);
  gProp->propSetInt(p, kOfxImageEffectPropSupportsTiles, 0, 0); gProp->propSetInt(p, kOfxImageEffectPropSupportsMultiResolution, 0, 0);
  gProp->propSetInt(p, kOfxImageEffectPropTemporalClipAccess, 0, 0); gProp->propSetInt(p, kOfxImageEffectPluginPropHostFrameThreading, 0, 0);
  gProp->propSetString(p, kOfxImageEffectPluginRenderThreadSafety, 0, kOfxImageEffectRenderUnsafe); gProp->propSetInt(p, kOfxImageEffectInstancePropSequentialRender, 0, 2);
  return kOfxStatOK;
}
static OfxStatus DescribeInContext(OfxImageEffectHandle e) {
  for (auto name : {kOfxImageEffectSimpleSourceClipName, kOfxImageEffectOutputClipName}) {
    OfxPropertySetHandle c{}; gFx->clipDefine(e, name, &c); gProp->propSetString(c, kOfxImageEffectPropSupportedComponents, 0, kOfxImageComponentRGBA); gProp->propSetInt(c, kOfxImageEffectPropSupportsTiles, 0, 0);
  }
  OfxParamSetHandle set{}; gFx->getParamSet(e, &set);
  for (auto& d : kDefs) {
    OfxPropertySetHandle p{}; gParam->paramDefine(set, d.type, d.name, &p); gProp->propSetString(p, kOfxPropLabel, 0, d.label); gProp->propSetString(p, kOfxParamPropHint, 0, d.hint);
    if (!strcmp(d.type, kOfxParamTypeDouble)) {
      gProp->propSetDouble(p, kOfxParamPropDefault, 0, d.def);
      for (auto k : {kOfxParamPropMin, kOfxParamPropDisplayMin}) gProp->propSetDouble(p, k, 0, d.lo);
      for (auto k : {kOfxParamPropMax, kOfxParamPropDisplayMax}) gProp->propSetDouble(p, k, 0, d.hi);
    } else {
      gProp->propSetInt(p, kOfxParamPropDefault, 0, (int)d.def);
      for (int i = 0; i < kNrMaxPasses && d.choices[i]; ++i) gProp->propSetString(p, kOfxParamPropChoiceOption, i, d.choices[i]);
    }
  }
  return kOfxStatOK;
}
static OfxStatus Create(OfxImageEffectHandle e) {
  auto* d = new Instance; d->id = gNext++; OfxPropertySetHandle p{}; OfxParamSetHandle set{}; gFx->getPropertySet(e, &p); gFx->getParamSet(e, &set);
  gFx->clipGetHandle(e, kOfxImageEffectSimpleSourceClipName, &d->src, nullptr); gFx->clipGetHandle(e, kOfxImageEffectOutputClipName, &d->dst, nullptr);
  for (int i = 0; i < COUNT; ++i) if (gParam->paramGetHandle(set, kDefs[i].name, &d->p[i], nullptr) != kOfxStatOK) d->p[i] = nullptr;
  gProp->propSetPointer(p, kOfxPropInstanceData, 0, d); return kOfxStatOK;
}
static OfxStatus Destroy(OfxImageEffectHandle e) {
  if (auto* d = Data(e)) { NrReleaseSession(d->id); OfxPropertySetHandle p{}; gFx->getPropertySet(e, &p); gProp->propSetPointer(p, kOfxPropInstanceData, 0, nullptr); delete d; }
  return kOfxStatOK;
}
struct Image {  // releases the host image when it goes out of scope
  OfxPropertySetHandle h{}; uint8_t* data = nullptr; int row = 0, b[4]{}, bytes = 0; bool rgba = false;
  OfxStatus Get(OfxImageClipHandle clip, double t) {
    const OfxStatus s = gFx->clipGetImage(clip, t, nullptr, &h); if (s != kOfxStatOK) { h = nullptr; return s; }
    void* p = nullptr; char *depth = nullptr, *comp = nullptr; gProp->propGetPointer(h, kOfxImagePropData, 0, &p); data = (uint8_t*)p; gProp->propGetInt(h, kOfxImagePropRowBytes, 0, &row);
    gProp->propGetIntN(h, kOfxImagePropBounds, 4, b); gProp->propGetString(h, kOfxImageEffectPropPixelDepth, 0, &depth); gProp->propGetString(h, kOfxImageEffectPropComponents, 0, &comp);
    rgba = comp && !strcmp(comp, kOfxImageComponentRGBA); bytes = !depth ? 0 : !strcmp(depth, kOfxBitDepthByte) ? 1 : !strcmp(depth, kOfxBitDepthShort) ? 2 : !strcmp(depth, kOfxBitDepthFloat) ? 4 : 0;
    return data && rgba && bytes && W() > 0 && H() > 0 && std::abs(row) >= W() * 4 * bytes ? kOfxStatOK : kOfxStatErrFormat;
  }
  int W() const { return b[2] - b[0]; } int H() const { return b[3] - b[1]; }
  uint8_t* Top() const { return data + int64_t(H() - 1) * row; }  // OFX stores the bottom row first
  ~Image() { if (h) gFx->clipReleaseImage(h); }
};
static bool PassThrough(const Image& s, const Image& d) {
  __try { for (int y = 0; y < s.H(); ++y) memcpy(d.data + int64_t(y) * d.row, s.data + int64_t(y) * s.row, size_t(s.W()) * 4 * s.bytes); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static OfxStatus Render(OfxImageEffectHandle e, OfxPropertySetHandle in) {
  Instance* d = Data(e); if (!d) return kOfxStatFailed; double time = 0; gProp->propGetDouble(in, kOfxPropTime, 0, &time);
  const double t0 = Ms(); Image s, o; OfxStatus st = s.Get(d->src, time); if (st == kOfxStatOK) st = o.Get(d->dst, time);
  if (st != kOfxStatOK) { NrLog("frame %.2f: no usable picture from the host (status %d, depth %d, rgba %d)", time, st, s.bytes, s.rgba); return st; }
  if (s.W() != o.W() || s.H() != o.H() || s.bytes != o.bytes) { NrLog("frame %.2f: source %dx%d and output %dx%d differ", time, s.W(), s.H(), o.W(), o.H()); return kOfxStatFailed; }
  auto num = [&](Id i) { double v = kDefs[i].def; if (d->p[i]) gParam->paramGetValueAtTime(d->p[i], time, &v); return float(v); };
  auto whole = [&](Id i) { int v = (int)kDefs[i].def; if (d->p[i]) gParam->paramGetValueAtTime(d->p[i], time, &v); return v; };
  const int view = whole(VIEW);
  // Timeline thumbnails and "Source" view need no GPU work.
  if (view == 1 || s.W() < 128 || s.H() < 72) return PassThrough(s, o) ? kOfxStatOK : kOfxStatFailed;
  NrFrame f{}; f.width = s.W(); f.height = s.H(); f.format = s.bytes == 1 ? NR_RGBA8 : s.bytes == 2 ? NR_RGBA16 : NR_RGBA32F; f.session = d->id; f.frame = time;
  f.src = s.Top(); f.srcPitch = -int64_t(s.row); f.dst = o.Top(); f.dstPitch = -int64_t(o.row); f.motion = whole(MOTION); f.style = whole(STYLE); f.preset = whole(MODEL) == 1 ? 1 : 2; f.autoMask = whole(AUTOMASK); f.linearLight = whole(LINEAR); f.lessLag = whole(LESS_LAG); f.sameLook = whole(SAME_LOOK); f.saveMemory = whole(SAVE_MEMORY);
  f.view = view == 2 ? 1 : view == 3 ? 2 : 0; f.intensity = whole(PASSES) + std::clamp(num(INTENSITY), 0.f, 1.f); f.localStructure = num(STRUCTURE); f.localTone = num(TONE); f.skin = num(SKIN); f.globalTone = -1; f.detail = num(STRENGTH); f.color = num(COLOR);
  f.hlStart = num(HL_START); f.hlEnd = (std::min)(1.f, f.hlStart + num(HL_SOFT)); f.hlMix = whole(HL_ON) || view == 3 ? num(HL_MIX) : 0;
  const double t1 = Ms(); NrTimings t{}; if (!NrRender(f, NrRuntimeDir(), &t)) return kOfxStatFailed;
  d->fetch += t1 - t0; d->engine += Ms() - t1; d->sum.gpuNeural += t.gpuNeural; d->sum.usedMotion += t.usedMotion; d->sum.reset += t.reset;
  if (++d->frames == 60) {
    NrLog("instance %llu, 60 frames to %.0f: %dx%d %d-bit, passes %d, intensity %.2f, host picture %.1f ms, engine %.1f ms (DLSS %.1f), motion used %d, restarts %d", d->id, time, f.width, f.height, s.bytes * 8, whole(PASSES) + 1, num(INTENSITY), d->fetch / 60, d->engine / 60, d->sum.gpuNeural / 60, d->sum.usedMotion, d->sum.reset);
    d->frames = 0; d->fetch = d->engine = 0; d->sum = {};
  }
  return kOfxStatOK;
}
static OfxStatus Main(const char* a, const void* h, OfxPropertySetHandle in, OfxPropertySetHandle) {
  auto e = (OfxImageEffectHandle)h;
  try {
    if (!strcmp(a, kOfxActionLoad)) {
      if (!gHost) return kOfxStatErrMissingHostFeature;
      gFx = (const OfxImageEffectSuiteV1*)gHost->fetchSuite(gHost->host, kOfxImageEffectSuite, 1); gProp = (const OfxPropertySuiteV1*)gHost->fetchSuite(gHost->host, kOfxPropertySuite, 1);
      gParam = (const OfxParameterSuiteV1*)gHost->fetchSuite(gHost->host, kOfxParameterSuite, 1); return gFx && gProp && gParam ? kOfxStatOK : kOfxStatErrMissingHostFeature;
    }
    if (!strcmp(a, kOfxActionUnload)) { NrShutdown(); return kOfxStatOK; }
    if (!strcmp(a, kOfxActionDescribe)) return Describe(e);
    if (!strcmp(a, kOfxImageEffectActionDescribeInContext)) return DescribeInContext(e);
    if (!strcmp(a, kOfxActionCreateInstance)) return Create(e);
    if (!strcmp(a, kOfxActionDestroyInstance)) return Destroy(e);
    if (!strcmp(a, kOfxImageEffectActionRender)) return Render(e, in);
  } catch (...) { NrLog("unexpected error in %s", a); return kOfxStatFailed; }
  return kOfxStatReplyDefault;
}
// Saved projects store this identifier, so it must never change once released.
static OfxPlugin gPlugin = {kOfxImageEffectPluginApi, kOfxImageEffectPluginApiVersion, "com.local.DLSS5ForVegasPro", 1, 1, [](OfxHost* h) { gHost = h; }, Main};
OfxExport int OfxGetNumberOfPlugins(void) { return 1; }
OfxExport OfxPlugin* OfxGetPlugin(int n) { return n == 0 ? &gPlugin : nullptr; }
