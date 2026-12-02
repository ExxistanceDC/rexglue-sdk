// The immediate drawer's fragment shader for an HDR10 swapchain on Vulkan (VulkanUIDrawContext::hdr10):
// immediate_hdr10.ps.hlsl (Direct3D 12's) with the Vulkan immediate drawer's bindings - the texture
// and sampler combined at set 0 binding 0, the vertex shader's outputs at locations 0 (texcoord) and 1
// (colour), the UI white (nits / 10000) in the push constants after the vertex shader's 8 bytes.
// The colour immediate_ps makes (texture times vertex colour, authored for an sRGB display), decoded
// with the 2.2 power, at the UI white level, in BT.2020 primaries, encoded with the SMPTE ST 2084 (PQ)
// curve. Alpha blending then happens on the PQ signal.
//
// Compiled with DXC (Tools\dxc) into vulkan_spirv/immediate_hdr10_ps.h (a uint32_t array, as the
// other SPIR-V headers):
//   dxc -nologo -spirv -fspv-target-env=vulkan1.0 -T ps_6_0 -E main -O3 -Fo immediate_hdr10_ps.spv
//       immediate_hdr10_vk.ps.hlsl

struct PushConstants {
  [[vk::offset(8)]] float hdr10_white;  // after the vertex shader's coordinate space
};
[[vk::push_constant]] PushConstants xe_push;
[[vk::combinedImageSampler]] [[vk::binding(0, 0)]] Texture2D<float4> xe_immediate_texture;
[[vk::combinedImageSampler]] [[vk::binding(0, 0)]] SamplerState xe_immediate_sampler;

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

float4 main([[vk::location(0)]] float2 texcoord : TEXCOORD0,
            [[vk::location(1)]] float4 color : COLOR0) : SV_Target {
  const float4 c = xe_immediate_texture.SampleLevel(xe_immediate_sampler, texcoord, 0.0) * color;
  const float3 bt2020 = mul(kBt709ToBt2020, pow(saturate(c.rgb), 2.2));
  return float4(Pq(bt2020 * xe_push.hdr10_white), c.a);
}
