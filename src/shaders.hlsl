// Compute passes that replace the per-pixel CPU work around DLSS Neural Rendering.
cbuffer Params : register(b0) {
  uint2 size; uint linearLight; uint hasMotion;
  float detail; float color; float hlStart; float hlEnd;
  float hlMix; uint view; uint2 flowSize;
  float flowGrid; float3 pad;
};
float3 Encode(float3 v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(max(v, 1e-8), 1 / 2.4) - 0.055; }
float3 Decode(float3 v) { return v <= 0.04045 ? v / 12.92 : pow((max(v, 0) + 0.055) / 1.055, 2.4); }

// Typed stores may truncate to half precision; round to nearest so the model sees exact input.
float3 ToHalf(float3 v) { return asfloat((asuint(v) + 0x1000) & ~0x1FFFu); }

#ifdef PREP
Texture2D<float4> src : register(t0);
RWTexture2D<float4> modelColor : register(u0);
RWTexture2D<unorm float4> flowInput : register(u1);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= size)) return;
  float4 s = src[p];
  float3 c = linearLight ? Encode(saturate(s.rgb)) : saturate(s.rgb);
  modelColor[p] = float4(ToHalf(c), saturate(s.a));
  if (hasMotion) flowInput[p] = float4(c, 1);
}
#endif

#ifdef BETWEEN
// Turns the result of one DLSS 5 pass into the input of the next, as if it were a new source picture.
Texture2D<float4> neural : register(t0);
Texture2D<float4> src : register(t1);
RWTexture2D<float4> modelColor : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= size)) return;
  modelColor[p] = float4(ToHalf(saturate(neural[p].rgb)), saturate(src[p].a));
}
#endif

#ifdef MOTION
Texture2D<int2> flow : register(t0);
RWTexture2D<float2> motion : register(u0);
float2 At(int2 q) { return flow[clamp(q, 0, int2(flowSize) - 1)] / 32.0; }
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= size)) return;
  if (!hasMotion) { motion[p] = 0; return; }
  float2 g = (p + 0.5) / flowGrid - 0.5;
  int2 b = int2(floor(g)); float2 f = g - b;
  float2 v = lerp(lerp(At(b), At(b + int2(1, 0)), f.x), lerp(At(b + int2(0, 1)), At(b + 1), f.x), f.y);
  motion[p] = ToHalf(float3(v, 0)).xy;
}
#endif

#ifdef FINISH
Texture2D<float4> src : register(t0);
Texture2D<float4> neural : register(t1);
Texture2D<float2> motion : register(t2);
RWTexture2D<float4> result : register(u0);
[numthreads(8, 8, 1)] void main(uint2 p : SV_DispatchThreadID) {
  if (any(p >= size)) return;
  float4 s = src[p];
  float3 base = linearLight ? Encode(saturate(s.rgb)) : saturate(s.rgb);
  float peak = max(base.r, max(base.g, base.b));
  float keep = hlMix * (peak >= hlEnd ? 1 : saturate((peak - hlStart) / max(hlEnd - hlStart, 1e-5)));
  if (view == 1) { result[p] = float4(saturate(0.5 + motion[p] / 64.0), 0.5, s.a); return; }
  if (view == 2) { result[p] = float4(keep.xxx, s.a); return; }
  float3 n = saturate(neural[p].rgb);
  n = lerp(dot(n, float3(0.2126, 0.7152, 0.0722)).xxx, n, color);
  float3 o = lerp(lerp(base, n, detail), base, keep);
  // Anything outside 0..1 (float projects) is carried over untouched rather than clipped.
  if (linearLight) o = Decode(o);
  result[p] = float4(o + (s.rgb - saturate(s.rgb)), s.a);
}
#endif
