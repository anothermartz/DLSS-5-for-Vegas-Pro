// Minimal OFX host: loads the built plugin the way Vegas does and renders raw RGBA frames through it.
#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
#include "ofxImageEffect.h"
#include "ofxParam.h"
struct Props { std::map<std::string, std::map<int, std::string>> s; std::map<std::string, std::map<int, int>> i; std::map<std::string, std::map<int, double>> d; std::map<std::string, std::map<int, void*>> p; };
struct Param { std::string type; Props props; double v = 0; };
struct Effect { Props props; std::map<std::string, Props> clips; std::map<std::string, Param> params; } fx;
static int images = 0, W, H, bytes = 1, gets = 0; static std::vector<uint8_t> srcBuf, dstBuf; static const char* depthName = kOfxBitDepthByte;
#define P(h) ((Props*)(h))
static OfxPropertySuiteV1 ps; static OfxImageEffectSuiteV1 es; static OfxParameterSuiteV1 as;
static OfxStatus paramAt(OfxParamHandle h, OfxTime t, ...) { auto* p = (Param*)h; va_list a; va_start(a, t); void* o = va_arg(a, void*); va_end(a); if (p->type == kOfxParamTypeDouble) *(double*)o = p->v; else *(int*)o = (int)p->v; return 0; }
static const void* fetch(OfxPropertySetHandle, const char* n, int) { if (!strcmp(n, kOfxImageEffectSuite)) return &es; if (!strcmp(n, kOfxPropertySuite)) return &ps; if (!strcmp(n, kOfxParameterSuite)) return &as; return nullptr; }
int main(int c, char** v) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  // host.exe plugin.ofx in.raw out.raw W H bytesPerChannel frames [param=value ...]
  W = atoi(v[4]); H = atoi(v[5]); bytes = atoi(v[6]); int n = atoi(v[7]); depthName = bytes == 1 ? kOfxBitDepthByte : bytes == 2 ? kOfxBitDepthShort : kOfxBitDepthFloat;
  ps.propSetString = [](OfxPropertySetHandle h, const char* k, int i, const char* x) -> OfxStatus { P(h)->s[k][i] = x; return 0; }; ps.propSetInt = [](OfxPropertySetHandle h, const char* k, int i, int x) -> OfxStatus { P(h)->i[k][i] = x; return 0; };
  ps.propSetDouble = [](OfxPropertySetHandle h, const char* k, int i, double x) -> OfxStatus { P(h)->d[k][i] = x; return 0; }; ps.propSetPointer = [](OfxPropertySetHandle h, const char* k, int i, void* x) -> OfxStatus { P(h)->p[k][i] = x; return 0; };
  ps.propGetString = [](OfxPropertySetHandle h, const char* k, int i, char** x) -> OfxStatus { *x = (char*)P(h)->s[k][i].c_str(); return 0; }; ps.propGetInt = [](OfxPropertySetHandle h, const char* k, int i, int* x) -> OfxStatus { *x = P(h)->i[k][i]; return 0; };
  ps.propGetIntN = [](OfxPropertySetHandle h, const char* k, int m, int* x) -> OfxStatus { for (int i = 0; i < m; ++i) x[i] = P(h)->i[k][i]; return 0; }; ps.propGetDouble = [](OfxPropertySetHandle h, const char* k, int i, double* x) -> OfxStatus { *x = P(h)->d[k][i]; return 0; };
  ps.propGetPointer = [](OfxPropertySetHandle h, const char* k, int i, void** x) -> OfxStatus { *x = P(h)->p[k][i]; return 0; };
  es.getPropertySet = [](OfxImageEffectHandle, OfxPropertySetHandle* h) -> OfxStatus { *h = (OfxPropertySetHandle)&fx.props; return 0; }; es.getParamSet = [](OfxImageEffectHandle, OfxParamSetHandle* h) -> OfxStatus { *h = (OfxParamSetHandle)&fx; return 0; };
  es.clipDefine = [](OfxImageEffectHandle, const char* k, OfxPropertySetHandle* h) -> OfxStatus { *h = (OfxPropertySetHandle)&fx.clips[k]; return 0; };
  es.clipGetHandle = [](OfxImageEffectHandle, const char* k, OfxImageClipHandle* h, OfxPropertySetHandle*) -> OfxStatus { if (!fx.clips.count(k)) return kOfxStatErrBadHandle; *h = (OfxImageClipHandle)&fx.clips[k]; return 0; };
  es.clipGetImage = [](OfxImageClipHandle h, OfxTime, const OfxRectD*, OfxPropertySetHandle* o) -> OfxStatus {
    auto* p = new Props; ++images; ++gets; auto& b = (Props*)h == &fx.clips[kOfxImageEffectOutputClipName] ? dstBuf : srcBuf; p->p[kOfxImagePropData][0] = b.data(); p->i[kOfxImagePropRowBytes][0] = W * 4 * bytes; p->i[kOfxImagePropBounds][2] = W; p->i[kOfxImagePropBounds][3] = H;
    p->s[kOfxImageEffectPropPixelDepth][0] = depthName; p->s[kOfxImageEffectPropComponents][0] = kOfxImageComponentRGBA; *o = (OfxPropertySetHandle)p; return 0; };
  es.clipReleaseImage = [](OfxPropertySetHandle h) -> OfxStatus { delete P(h); --images; return 0; };
  as.paramDefine = [](OfxParamSetHandle, const char* t, const char* k, OfxPropertySetHandle* h) -> OfxStatus { fx.params[k].type = t; *h = (OfxPropertySetHandle)&fx.params[k].props; return 0; };
  as.paramGetHandle = [](OfxParamSetHandle, const char* k, OfxParamHandle* h, OfxPropertySetHandle*) -> OfxStatus { if (!fx.params.count(k)) return kOfxStatErrUnknown; *h = (OfxParamHandle)&fx.params[k]; return 0; }; as.paramGetValueAtTime = paramAt;
  HMODULE m = LoadLibraryA(v[1]); if (!m) { printf("load failed %lu\n", GetLastError()); return 1; }
  auto num = (int (*)())GetProcAddress(m, "OfxGetNumberOfPlugins"); auto get = (OfxPlugin * (*)(int)) GetProcAddress(m, "OfxGetPlugin"); OfxPlugin* p = get(0); printf("%d plugin: %s\n", num(), p->pluginIdentifier);
  OfxHost host{(OfxPropertySetHandle)&fx.props, fetch}; p->setHost(&host); auto act = [&](const char* a, Props* in = nullptr) { int r = p->mainEntry(a, &fx, (OfxPropertySetHandle)in, nullptr); if (r) printf("%s -> %d\n", a, r); return r; };
  Props ctx; ctx.s[kOfxImageEffectPropContext][0] = kOfxImageEffectContextFilter; if (act(kOfxActionLoad) || act(kOfxActionDescribe) || act(kOfxImageEffectActionDescribeInContext, &ctx)) return 1;
  for (auto& [k, q] : fx.params) q.v = q.type == kOfxParamTypeDouble ? q.props.d[kOfxParamPropDefault][0] : q.props.i[kOfxParamPropDefault][0];
  for (int i = 8; i < c; ++i) { std::string a = v[i]; auto e = a.find('='); if (!fx.params.count(a.substr(0, e))) { printf("no parameter %s\n", a.c_str()); return 1; } fx.params[a.substr(0, e)].v = atof(a.c_str() + e + 1); }
  if (act(kOfxActionCreateInstance)) return 1; size_t sz = size_t(W) * H * 4 * bytes; srcBuf.resize(sz); dstBuf.resize(sz); FILE *in = fopen(v[2], "rb"), *out = fopen(v[3], "wb"); int ok = 0; LARGE_INTEGER a, b, f; QueryPerformanceFrequency(&f); double tot = 0; size_t row = sz / H;
  for (int k = 0; k < n; ++k) {
    std::vector<uint8_t> t(sz); if (fread(t.data(), 1, sz, in) != sz) break; for (int y = 0; y < H; ++y) memcpy(&srcBuf[y * row], &t[(H - 1 - y) * row], row); Props r; r.d[kOfxPropTime][0] = 300 + k; QueryPerformanceCounter(&a); ok += act(kOfxImageEffectActionRender, &r) == 0; QueryPerformanceCounter(&b); if (k > 4) tot += double(b.QuadPart - a.QuadPart) * 1000 / f.QuadPart;
    for (int y = 0; y < H; ++y) memcpy(&t[(H - 1 - y) * row], &dstBuf[y * row], row); fwrite(t.data(), 1, sz, out);
  }
  fclose(out); act(kOfxActionDestroyInstance); act(kOfxActionUnload); printf("rendered %d/%d, %.1f ms per frame, images left open %d\n", ok, n, n > 5 ? tot / (n - 5) : 0, images); fflush(stdout); return ok == n && !images ? 0 : 1;
}
