// Small shaders of the backend's own passes, compiled with fxc while
// building: compiled at their first use, in the middle of a frame, the ones
// for mipmaps alone took 5 ms.

// A triangle over the whole target.
void mipgen_vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
  uv = float2((id << 1) & 2, id & 2);
  pos = float4(uv * 2.0 - 1.0, 0.0, 1.0);
  uv.y = 1.0 - uv.y;
}

// Linear downsampling: pixel centres of the smaller mip fall between two
// (2D: 2x2, 3D: 2x2x2) texels of the larger one.
#ifdef DIM
#if DIM == 0
Texture1DArray<float4> srcTex : register(t0);
#elif DIM == 1
Texture2DArray<float4> srcTex : register(t0);
#else
Texture3D<float4> srcTex : register(t0);
#endif
SamplerState samp : register(s0);
cbuffer slice : register(b0) { float sliceDepth; };

float4 mipgen_ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
#if DIM == 0
  return srcTex.SampleLevel(samp, float2(uv.x, 0.0), 0.0);
#elif DIM == 1
  return srcTex.SampleLevel(samp, float3(uv, 0.0), 0.0);
#else
  return srcTex.SampleLevel(samp, float3(uv, sliceDepth), 0.0);
#endif
}
#endif

// DrawAuto: how many vertices stream output wrote behind the offset the
// buffer is bound with, as the arguments of an indirect draw.
#ifdef DRAW_AUTO
ByteAddressBuffer filled : register(t0);
RWByteAddressBuffer arguments : register(u0);
cbuffer vertex : register(b0) { uint stride; uint offset; };

[numthreads(1, 1, 1)]
void draw_auto_cs() {
  const uint size = filled.Load(0);
  arguments.Store4(0, uint4(size > offset ? (size - offset) / stride : 0, 1, 0, 0));
}
#endif
