/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <cstdint>
#include <vector>

#include <rex/assert.h>
#include <rex/graphics/pipeline/shader/dxbc_translator.h>

namespace rex::graphics {

// Direct3D 12 geometry shaders emulating Xenos primitive types the host does not have - points
// with a size, rectangle lists, quad lists, wide lines - and the cylindrical wrapping of
// interpolated coordinates the host rasterizer does not have, after vertex shaders translated by
// DxbcShaderTranslator (they consume its vertex shader outputs). Stateless; moved out of the D3D12
// backend's PipelineCache so other D3D12 backends can use them.
enum class DxbcGeometryShaderType : uint32_t {
  kNone,
  kPointList,
  kRectangleList,
  kQuadList,
  // Lines (lists, strips) with a width: each line as a strip of 2 triangles, widened along its
  // minor screen axis (x-major lines vertically, y-major horizontally) by the width in
  // point_constant_diameter.x, scaled to the host with point_screen_diameter_to_ndc_radius as a
  // point's diameter is. Host lines are 1 host pixel wide at any resolution scale.
  kLineList,
  // Triangles (lists, strips, fans) with cylindrical wrapping of interpolated coordinates
  // (SQ_WRAPPING_0/1, D3D9's D3DRS_WRAP0-15): each triangle passed through unchanged, except that
  // every component flagged in interpolator_wrap of the second and third vertex is moved by whole
  // units to within 0.5 of the first vertex's (v -= round(v - v0)), so the rasterizer
  // interpolates it the short way round the wrap (0.99 to -0.01 is a step of 0.02, not 1.0).
  // The only type that also passes the motion vector variant's clip positions (XEMOTION0, 1).
  kTriangleWrap,
};

struct DxbcGeometryShaderKey {
  union {
    uint32_t key;
    struct {
      DxbcGeometryShaderType type : 3;
      uint32_t interpolator_count : 5;
      uint32_t user_clip_plane_count : 3;
      uint32_t user_clip_plane_cull : 1;
      uint32_t has_vertex_kill_and : 1;
      uint32_t has_point_size : 1;
      uint32_t has_point_coordinates : 1;
      // PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives.
      uint32_t point_ps_ucp_mode : 2;
      // The vertex shader writes the motion vector variant's two clip positions (XEMOTION0, 1,
      // after the interpolators; DxbcShaderTranslator with clip correction). kTriangleWrap only.
      uint32_t has_motion_vectors : 1;
    };
  };
  // kTriangleWrap: the components to wrap, 4 bits per host interpolator (TEXCOORD#, the guest
  // interpolators in the interpolator mask, packed in order): bit 4 * i + c is component c (x, y,
  // z, w) of TEXCOORD i. The first 8 host interpolators; 0 for the other types.
  uint32_t interpolator_wrap;

  DxbcGeometryShaderKey() : key(0), interpolator_wrap(0) {
    static_assert_size(*this, sizeof(uint32_t) * 2);
  }

  struct Hasher {
    size_t operator()(const DxbcGeometryShaderKey& key) const {
      return std::hash<uint64_t>{}(uint64_t(key.key) | (uint64_t(key.interpolator_wrap) << 32));
    }
  };
  bool operator==(const DxbcGeometryShaderKey& other_key) const {
    return key == other_key.key && interpolator_wrap == other_key.interpolator_wrap;
  }
  bool operator!=(const DxbcGeometryShaderKey& other_key) const { return !(*this == other_key); }
};

// The geometry shader a draw with these translated shader modifications needs; false for kNone.
// interpolator_wrap: kTriangleWrap's components to wrap, as DxbcGeometryShaderKey::interpolator_wrap
// (ignored by the other types; a kTriangleWrap with nothing to wrap needs no geometry shader).
bool GetDxbcGeometryShaderKey(DxbcGeometryShaderType type,
                              DxbcShaderTranslator::Modification vertex_shader_modification,
                              DxbcShaderTranslator::Modification pixel_shader_modification,
                              DxbcGeometryShaderKey& key_out, uint32_t interpolator_wrap = 0);

// The host interpolator wrap mask (DxbcGeometryShaderKey::interpolator_wrap) of guest
// SQ_WRAPPING_0 / SQ_WRAPPING_1 for the guest interpolators in interpolator_mask (the
// translator's interpolator mask: bit n is guest interpolator n, exported by the vertex shader as
// o#n and read by the pixel shader as r#n; the host passes only these, packed in order as
// TEXCOORD0, 1, ...).
//
// Register layout: SQ_WRAPPING_0 (0x2183) holds 4 bits per interpolator for interpolators 0-7
// (bits 4n-4n+3: interpolator n), SQ_WRAPPING_1 (0x2184) interpolators 8-15. Evidence: the Adreno
// 2xx register database (the same ATI Yamato lineage as the Xenos, with SQ_INTERPOLATOR_CNTL at
// 0x2182 and the SQ_WRAPPING pair at 0x2183 / 0x2184 as here; Linux
// drivers/gpu/drm/msm/registers/adreno/a2xx.xml) names their fields PARAM_WRAP_0-7 and
// PARAM_WRAP_8-15, 4 bits each. Within a field, bit c is component c, as in D3D9's D3DRS_WRAPn
// values (D3DWRAPCOORD_0-3 = 1, 2, 4, 8 for x, y, z, w). That part is inferred from use: Forza
// Motorsport 4 sets SQ_WRAPPING_0 = 4 (and SQ_WRAPPING_1 = 0) exactly on the vertex shaders that
// write an azimuth texture coordinate to o0.z (0.99 on one side of the cut, -0.01 on the other),
// and on no other draw - interpolator 0, bit 2: z.
uint32_t GetDxbcGeometryShaderInterpolatorWrap(uint32_t sq_wrapping_0, uint32_t sq_wrapping_1,
                                               uint32_t interpolator_mask);

// Builds the DXBC container of that geometry shader.
void CreateDxbcGeometryShader(DxbcGeometryShaderKey key, std::vector<uint32_t>& shader_out);

}  // namespace rex::graphics
