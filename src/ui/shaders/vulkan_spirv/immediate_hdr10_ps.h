// Generated with DXC (Tools\dxc) from ../immediate_hdr10_vk.ps.hlsl, see there.
#if 0
; SPIR-V
; Version: 1.0
; Generator: Google spiregg; 0
; Bound: 79
; Schema: 0
               OpCapability Shader
          %1 = OpExtInstImport "GLSL.std.450"
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %in_var_TEXCOORD0 %in_var_COLOR0 %out_var_SV_Target
               OpExecutionMode %main OriginUpperLeft
               OpSource HLSL 600
               OpName %type_PushConstant_PushConstants "type.PushConstant.PushConstants"
               OpMemberName %type_PushConstant_PushConstants 0 "hdr10_white"
               OpName %xe_push "xe_push"
               OpName %type_2d_image "type.2d.image"
               OpName %xe_immediate_texture "xe_immediate_texture"
               OpName %in_var_TEXCOORD0 "in.var.TEXCOORD0"
               OpName %in_var_COLOR0 "in.var.COLOR0"
               OpName %out_var_SV_Target "out.var.SV_Target"
               OpName %main "main"
               OpName %type_sampled_image "type.sampled.image"
               OpDecorate %in_var_TEXCOORD0 Location 0
               OpDecorate %in_var_COLOR0 Location 1
               OpDecorate %out_var_SV_Target Location 0
               OpDecorate %xe_immediate_texture DescriptorSet 0
               OpDecorate %xe_immediate_texture Binding 0
               OpMemberDecorate %type_PushConstant_PushConstants 0 Offset 8
               OpDecorate %type_PushConstant_PushConstants Block
      %float = OpTypeFloat 32
%float_0_627403975 = OpConstant %float 0.627403975
%float_0_329281986 = OpConstant %float 0.329281986
%float_0_0433136001 = OpConstant %float 0.0433136001
%float_0_0690969974 = OpConstant %float 0.0690969974
%float_0_919539988 = OpConstant %float 0.919539988
%float_0_0113612004 = OpConstant %float 0.0113612004
%float_0_0163915996 = OpConstant %float 0.0163915996
%float_0_088013202 = OpConstant %float 0.088013202
%float_0_895595014 = OpConstant %float 0.895595014
    %float_0 = OpConstant %float 0
    %v3float = OpTypeVector %float 3
         %23 = OpConstantComposite %v3float %float_0 %float_0 %float_0
    %float_1 = OpConstant %float 1
         %25 = OpConstantComposite %v3float %float_1 %float_1 %float_1
%float_2_20000005 = OpConstant %float 2.20000005
         %27 = OpConstantComposite %v3float %float_2_20000005 %float_2_20000005 %float_2_20000005
        %int = OpTypeInt 32 1
      %int_0 = OpConstant %int 0
%float_0_159301758 = OpConstant %float 0.159301758
%float_78_84375 = OpConstant %float 78.84375
%float_0_8359375 = OpConstant %float 0.8359375
%float_18_8515625 = OpConstant %float 18.8515625
%float_18_6875 = OpConstant %float 18.6875
         %35 = OpConstantComposite %v3float %float_0_159301758 %float_0_159301758 %float_0_159301758
         %36 = OpConstantComposite %v3float %float_0_8359375 %float_0_8359375 %float_0_8359375
         %37 = OpConstantComposite %v3float %float_78_84375 %float_78_84375 %float_78_84375
%type_PushConstant_PushConstants = OpTypeStruct %float
%_ptr_PushConstant_type_PushConstant_PushConstants = OpTypePointer PushConstant %type_PushConstant_PushConstants
%type_2d_image = OpTypeImage %float 2D 2 0 0 1 Unknown
%mat3v3float = OpTypeMatrix %v3float 3
    %v2float = OpTypeVector %float 2
%_ptr_Input_v2float = OpTypePointer Input %v2float
    %v4float = OpTypeVector %float 4
%_ptr_Input_v4float = OpTypePointer Input %v4float
%_ptr_Output_v4float = OpTypePointer Output %v4float
       %void = OpTypeVoid
         %46 = OpTypeFunction %void
%type_sampled_image = OpTypeSampledImage %type_2d_image
%_ptr_PushConstant_float = OpTypePointer PushConstant %float
    %xe_push = OpVariable %_ptr_PushConstant_type_PushConstant_PushConstants PushConstant
%in_var_TEXCOORD0 = OpVariable %_ptr_Input_v2float Input
%in_var_COLOR0 = OpVariable %_ptr_Input_v4float Input
%out_var_SV_Target = OpVariable %_ptr_Output_v4float Output
         %48 = OpConstantComposite %v3float %float_0_627403975 %float_0_329281986 %float_0_0433136001
         %49 = OpConstantComposite %v3float %float_0_0690969974 %float_0_919539988 %float_0_0113612004
         %50 = OpConstantComposite %v3float %float_0_0163915996 %float_0_088013202 %float_0_895595014
         %51 = OpConstantComposite %mat3v3float %48 %49 %50
%_ptr_UniformConstant_type_sampled_image = OpTypePointer UniformConstant %type_sampled_image
%xe_immediate_texture = OpVariable %_ptr_UniformConstant_type_sampled_image UniformConstant
       %main = OpFunction %void None %46
         %53 = OpLabel
         %54 = OpLoad %v2float %in_var_TEXCOORD0
         %55 = OpLoad %v4float %in_var_COLOR0
         %56 = OpLoad %type_sampled_image %xe_immediate_texture
         %57 = OpImageSampleExplicitLod %v4float %56 %54 Lod %float_0
         %58 = OpFMul %v4float %57 %55
         %59 = OpVectorShuffle %v3float %58 %58 0 1 2
         %60 = OpExtInst %v3float %1 FClamp %59 %23 %25
         %61 = OpExtInst %v3float %1 Pow %60 %27
         %62 = OpVectorTimesMatrix %v3float %61 %51
         %63 = OpAccessChain %_ptr_PushConstant_float %xe_push %int_0
         %64 = OpLoad %float %63
         %65 = OpVectorTimesScalar %v3float %62 %64
         %66 = OpExtInst %v3float %1 NMax %65 %23
         %67 = OpExtInst %v3float %1 Pow %66 %35
         %68 = OpVectorTimesScalar %v3float %67 %float_18_8515625
         %69 = OpFAdd %v3float %36 %68
         %70 = OpVectorTimesScalar %v3float %67 %float_18_6875
         %71 = OpFAdd %v3float %25 %70
         %72 = OpFDiv %v3float %69 %71
         %73 = OpExtInst %v3float %1 Pow %72 %37
         %74 = OpCompositeExtract %float %58 3
         %75 = OpCompositeExtract %float %73 0
         %76 = OpCompositeExtract %float %73 1
         %77 = OpCompositeExtract %float %73 2
         %78 = OpCompositeConstruct %v4float %75 %76 %77 %74
               OpStore %out_var_SV_Target %78
               OpReturn
               OpFunctionEnd
#endif

const uint32_t immediate_hdr10_ps[] = {
    0x07230203, 0x00010000, 0x000E0000, 0x0000004F, 0x00000000, 0x00020011, 0x00000001, 0x0006000B,
    0x00000001, 0x4C534C47, 0x6474732E, 0x3035342E, 0x00000000, 0x0003000E, 0x00000000, 0x00000001,
    0x0008000F, 0x00000004, 0x00000002, 0x6E69616D, 0x00000000, 0x00000003, 0x00000004, 0x00000005,
    0x00030010, 0x00000002, 0x00000007, 0x00030003, 0x00000005, 0x00000258, 0x000A0005, 0x00000006,
    0x65707974, 0x7375502E, 0x6E6F4368, 0x6E617473, 0x75502E74, 0x6F436873, 0x6174736E, 0x0073746E,
    0x00060006, 0x00000006, 0x00000000, 0x31726468, 0x68775F30, 0x00657469, 0x00040005, 0x00000007,
    0x705F6578, 0x00687375, 0x00060005, 0x00000008, 0x65707974, 0x2E64322E, 0x67616D69, 0x00000065,
    0x00080005, 0x00000009, 0x695F6578, 0x64656D6D, 0x65746169, 0x7865745F, 0x65727574, 0x00000000,
    0x00070005, 0x00000003, 0x762E6E69, 0x542E7261, 0x4F435845, 0x3044524F, 0x00000000, 0x00060005,
    0x00000004, 0x762E6E69, 0x432E7261, 0x524F4C4F, 0x00000030, 0x00070005, 0x00000005, 0x2E74756F,
    0x2E726176, 0x545F5653, 0x65677261, 0x00000074, 0x00040005, 0x00000002, 0x6E69616D, 0x00000000,
    0x00070005, 0x0000000A, 0x65707974, 0x6D61732E, 0x64656C70, 0x616D692E, 0x00006567, 0x00040047,
    0x00000003, 0x0000001E, 0x00000000, 0x00040047, 0x00000004, 0x0000001E, 0x00000001, 0x00040047,
    0x00000005, 0x0000001E, 0x00000000, 0x00040047, 0x00000009, 0x00000022, 0x00000000, 0x00040047,
    0x00000009, 0x00000021, 0x00000000, 0x00050048, 0x00000006, 0x00000000, 0x00000023, 0x00000008,
    0x00030047, 0x00000006, 0x00000002, 0x00030016, 0x0000000B, 0x00000020, 0x0004002B, 0x0000000B,
    0x0000000C, 0x3F209D8C, 0x0004002B, 0x0000000B, 0x0000000D, 0x3EA897A6, 0x0004002B, 0x0000000B,
    0x0000000E, 0x3D31699A, 0x0004002B, 0x0000000B, 0x0000000F, 0x3D8D82BA, 0x0004002B, 0x0000000B,
    0x00000010, 0x3F6B66F9, 0x0004002B, 0x0000000B, 0x00000011, 0x3C3A2454, 0x0004002B, 0x0000000B,
    0x00000012, 0x3C8647AD, 0x0004002B, 0x0000000B, 0x00000013, 0x3DB44044, 0x0004002B, 0x0000000B,
    0x00000014, 0x3F6545B7, 0x0004002B, 0x0000000B, 0x00000015, 0x00000000, 0x00040017, 0x00000016,
    0x0000000B, 0x00000003, 0x0006002C, 0x00000016, 0x00000017, 0x00000015, 0x00000015, 0x00000015,
    0x0004002B, 0x0000000B, 0x00000018, 0x3F800000, 0x0006002C, 0x00000016, 0x00000019, 0x00000018,
    0x00000018, 0x00000018, 0x0004002B, 0x0000000B, 0x0000001A, 0x400CCCCD, 0x0006002C, 0x00000016,
    0x0000001B, 0x0000001A, 0x0000001A, 0x0000001A, 0x00040015, 0x0000001C, 0x00000020, 0x00000001,
    0x0004002B, 0x0000001C, 0x0000001D, 0x00000000, 0x0004002B, 0x0000000B, 0x0000001E, 0x3E232000,
    0x0004002B, 0x0000000B, 0x0000001F, 0x429DB000, 0x0004002B, 0x0000000B, 0x00000020, 0x3F560000,
    0x0004002B, 0x0000000B, 0x00000021, 0x4196D000, 0x0004002B, 0x0000000B, 0x00000022, 0x41958000,
    0x0006002C, 0x00000016, 0x00000023, 0x0000001E, 0x0000001E, 0x0000001E, 0x0006002C, 0x00000016,
    0x00000024, 0x00000020, 0x00000020, 0x00000020, 0x0006002C, 0x00000016, 0x00000025, 0x0000001F,
    0x0000001F, 0x0000001F, 0x0003001E, 0x00000006, 0x0000000B, 0x00040020, 0x00000026, 0x00000009,
    0x00000006, 0x00090019, 0x00000008, 0x0000000B, 0x00000001, 0x00000002, 0x00000000, 0x00000000,
    0x00000001, 0x00000000, 0x00040018, 0x00000027, 0x00000016, 0x00000003, 0x00040017, 0x00000028,
    0x0000000B, 0x00000002, 0x00040020, 0x00000029, 0x00000001, 0x00000028, 0x00040017, 0x0000002A,
    0x0000000B, 0x00000004, 0x00040020, 0x0000002B, 0x00000001, 0x0000002A, 0x00040020, 0x0000002C,
    0x00000003, 0x0000002A, 0x00020013, 0x0000002D, 0x00030021, 0x0000002E, 0x0000002D, 0x0003001B,
    0x0000000A, 0x00000008, 0x00040020, 0x0000002F, 0x00000009, 0x0000000B, 0x0004003B, 0x00000026,
    0x00000007, 0x00000009, 0x0004003B, 0x00000029, 0x00000003, 0x00000001, 0x0004003B, 0x0000002B,
    0x00000004, 0x00000001, 0x0004003B, 0x0000002C, 0x00000005, 0x00000003, 0x0006002C, 0x00000016,
    0x00000030, 0x0000000C, 0x0000000D, 0x0000000E, 0x0006002C, 0x00000016, 0x00000031, 0x0000000F,
    0x00000010, 0x00000011, 0x0006002C, 0x00000016, 0x00000032, 0x00000012, 0x00000013, 0x00000014,
    0x0006002C, 0x00000027, 0x00000033, 0x00000030, 0x00000031, 0x00000032, 0x00040020, 0x00000034,
    0x00000000, 0x0000000A, 0x0004003B, 0x00000034, 0x00000009, 0x00000000, 0x00050036, 0x0000002D,
    0x00000002, 0x00000000, 0x0000002E, 0x000200F8, 0x00000035, 0x0004003D, 0x00000028, 0x00000036,
    0x00000003, 0x0004003D, 0x0000002A, 0x00000037, 0x00000004, 0x0004003D, 0x0000000A, 0x00000038,
    0x00000009, 0x00070058, 0x0000002A, 0x00000039, 0x00000038, 0x00000036, 0x00000002, 0x00000015,
    0x00050085, 0x0000002A, 0x0000003A, 0x00000039, 0x00000037, 0x0008004F, 0x00000016, 0x0000003B,
    0x0000003A, 0x0000003A, 0x00000000, 0x00000001, 0x00000002, 0x0008000C, 0x00000016, 0x0000003C,
    0x00000001, 0x0000002B, 0x0000003B, 0x00000017, 0x00000019, 0x0007000C, 0x00000016, 0x0000003D,
    0x00000001, 0x0000001A, 0x0000003C, 0x0000001B, 0x00050090, 0x00000016, 0x0000003E, 0x0000003D,
    0x00000033, 0x00050041, 0x0000002F, 0x0000003F, 0x00000007, 0x0000001D, 0x0004003D, 0x0000000B,
    0x00000040, 0x0000003F, 0x0005008E, 0x00000016, 0x00000041, 0x0000003E, 0x00000040, 0x0007000C,
    0x00000016, 0x00000042, 0x00000001, 0x00000050, 0x00000041, 0x00000017, 0x0007000C, 0x00000016,
    0x00000043, 0x00000001, 0x0000001A, 0x00000042, 0x00000023, 0x0005008E, 0x00000016, 0x00000044,
    0x00000043, 0x00000021, 0x00050081, 0x00000016, 0x00000045, 0x00000024, 0x00000044, 0x0005008E,
    0x00000016, 0x00000046, 0x00000043, 0x00000022, 0x00050081, 0x00000016, 0x00000047, 0x00000019,
    0x00000046, 0x00050088, 0x00000016, 0x00000048, 0x00000045, 0x00000047, 0x0007000C, 0x00000016,
    0x00000049, 0x00000001, 0x0000001A, 0x00000048, 0x00000025, 0x00050051, 0x0000000B, 0x0000004A,
    0x0000003A, 0x00000003, 0x00050051, 0x0000000B, 0x0000004B, 0x00000049, 0x00000000, 0x00050051,
    0x0000000B, 0x0000004C, 0x00000049, 0x00000001, 0x00050051, 0x0000000B, 0x0000004D, 0x00000049,
    0x00000002, 0x00070050, 0x0000002A, 0x0000004E, 0x0000004B, 0x0000004C, 0x0000004D, 0x0000004A,
    0x0003003E, 0x00000005, 0x0000004E, 0x000100FD, 0x00010038,
};
