// Clamps the signed 16-bit integers a resolve wrote to 0x7FFF (draw_util::ResolveInfo::
// clamp_signed_integer_16): the copy shaders packed them as unsigned integers, so every value at
// or above 0x8000 is one the guest clamped to 32767. Uses the resolve copy root signature (b0
// constants, u0 destination); the destination is an R32_UINT view of the shared memory.
//
// DXIL, built with DXC (not part of the SDK build):
//   dxc -nologo -T cs_6_0 -E main -O3 -Vn resolve_clamp_signed_16_cs
//       -Fh bytecode/d3d12_6_0/resolve_clamp_signed_16_cs.h resolve_clamp_signed_16.cs.hlsl

cbuffer XeResolveClampConstants : register(b0) {
  uint xe_clamp_first_dword;   // in the R32_UINT view
  uint xe_clamp_dword_count;
  uint xe_clamp_byte_swapped;  // any destination endianness but none and 16-in-32
};
RWBuffer<uint> xe_clamp_dest : register(u0);

uint XeSwap8In16(uint value) {
  return ((value & 0x00FF00FFu) << 8u) | ((value >> 8u) & 0x00FF00FFu);
}

[numthreads(64, 1, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  if (xe_thread_id.x >= xe_clamp_dword_count) {
    return;
  }
  uint index = xe_clamp_first_dword + xe_thread_id.x;
  uint guest = xe_clamp_dest[index];
  // Each 16-bit half in host byte order (the wider swaps also move the halves, which does not
  // matter per half).
  uint value = xe_clamp_byte_swapped ? XeSwap8In16(guest) : guest;
  uint clamped = min(value & 0xFFFFu, 0x7FFFu) | (min(value >> 16u, 0x7FFFu) << 16u);
  if (clamped != value) {
    xe_clamp_dest[index] = xe_clamp_byte_swapped ? XeSwap8In16(clamped) : clamped;
  }
}
