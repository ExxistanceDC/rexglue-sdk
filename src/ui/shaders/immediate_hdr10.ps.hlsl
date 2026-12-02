// The immediate drawer's pixel shader for an HDR10 swap chain (D3D12UIDrawContext::hdr10): the
// colour immediate_ps makes (texture times vertex colour, authored for an sRGB display), decoded
// with the 2.2 power, at the UI white level, in BT.2020 primaries, encoded with the SMPTE ST 2084
// (PQ) curve. Alpha blending then happens on the PQ signal.
//
// Compiled with the Windows SDK's FXC into bytecode/d3d12_5_1/immediate_hdr10_ps.h:
//   fxc /nologo /T ps_5_1 /E main /O3 /Fh immediate_hdr10_ps.h /Vn immediate_hdr10_ps
//       immediate_hdr10.ps.hlsl

cbuffer push_consts_xe : register(b0) {
  float2 xe_coordinate_space_size_inv;  // the vertex shader's
  float xe_hdr10_white;                 // the UI's white, nits / 10000
};
Texture2D<float4> xe_immediate_texture : register(t0);
SamplerState xe_immediate_texture_xe_sampler : register(s0);

static const float3x3 kBt709ToBt2020 = {
    0.6274040, 0.3292820, 0.0433136,
    0.0690970, 0.9195400, 0.0113612,
    0.0163916, 0.0880132, 0.8955950};

float3 Pq(float3 y) {  // y: luminance / 10000 nits
  const float m1 = 0.1593017578125, m2 = 78.84375;
  const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
  const float3 p = pow(max(y, 0.0), m1);
  return pow((c1 + c2 * p) / (1.0 + c3 * p), m2);
}

float4 main(float2 texcoord : TEXCOORD0, float4 color : COLOR0) : SV_Target {
  const float4 c =
      xe_immediate_texture.SampleLevel(xe_immediate_texture_xe_sampler, texcoord, 0.0) * color;
  const float3 bt2020 = mul(kBt709ToBt2020, pow(saturate(c.rgb), 2.2));
  return float4(Pq(bt2020 * xe_hdr10_white), c.a);
}
