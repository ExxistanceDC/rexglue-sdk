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
// with a size, rectangle lists and quad lists - after vertex shaders translated by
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
};

union DxbcGeometryShaderKey {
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
  };

  DxbcGeometryShaderKey() : key(0) { static_assert_size(*this, sizeof(key)); }

  struct Hasher {
    size_t operator()(const DxbcGeometryShaderKey& key) const {
      return std::hash<uint32_t>{}(key.key);
    }
  };
  bool operator==(const DxbcGeometryShaderKey& other_key) const { return key == other_key.key; }
  bool operator!=(const DxbcGeometryShaderKey& other_key) const { return !(*this == other_key); }
};

// The geometry shader a draw with these translated shader modifications needs; false for kNone.
bool GetDxbcGeometryShaderKey(DxbcGeometryShaderType type,
                              DxbcShaderTranslator::Modification vertex_shader_modification,
                              DxbcShaderTranslator::Modification pixel_shader_modification,
                              DxbcGeometryShaderKey& key_out);

// Builds the DXBC container of that geometry shader.
void CreateDxbcGeometryShader(DxbcGeometryShaderKey key, std::vector<uint32_t>& shader_out);

}  // namespace rex::graphics
