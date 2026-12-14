// Present pass: samples the semi-planar luma and chroma textures, converts YCbCr to RGB and writes the
// swapchain. Scaling happens here through the viewport and the bilinear sampler (ADR 0007).
// Compiled offline by tools/compile_shaders.sh into src/present_shaders.h.
//
// SDL_GPU binding rules: fragment textures and samplers in space2, fragment uniforms in space3.

struct VertexOutput
{
    float2 TexCoord : TEXCOORD0;
    float4 Position : SV_Position;
};

// One triangle that covers the viewport. Vertex 0, 1 and 2 land at (-1,-1), (3,-1) and (-1,3).
VertexOutput VertexMain(uint VertexIndex : SV_VertexID)
{
    VertexOutput Output;
    const float2 Corner = float2((VertexIndex << 1) & 2, VertexIndex & 2);
    Output.Position = float4(Corner * 2.0 - 1.0, 0.0, 1.0);
    Output.TexCoord = float2(Corner.x, 1.0 - Corner.y);
    return Output;
}

// Vulkan wants combined image samplers. The attribute only exists for SPIR-V output.
#ifdef __spirv__
#define COMBINED_IMAGE_SAMPLER [[vk::combinedImageSampler]]
#else
#define COMBINED_IMAGE_SAMPLER
#endif

COMBINED_IMAGE_SAMPLER Texture2D<float> LumaTexture : register(t0, space2);
COMBINED_IMAGE_SAMPLER SamplerState LumaSampler : register(s0, space2);
COMBINED_IMAGE_SAMPLER Texture2D<float2> ChromaTexture : register(t1, space2);
COMBINED_IMAGE_SAMPLER SamplerState ChromaSampler : register(s1, space2);

// Each row maps (Y, Cb, Cr, 1) to one output channel, with range expansion and offsets folded in.
cbuffer ColorConversion : register(b0, space3)
{
    float4 RedRow;
    float4 GreenRow;
    float4 BlueRow;
};

float4 FragmentMain(VertexOutput Input) : SV_Target0
{
    const float4 YCbCr = float4(LumaTexture.Sample(LumaSampler, Input.TexCoord),
                                ChromaTexture.Sample(ChromaSampler, Input.TexCoord), 1.0);
    const float3 Rgb = float3(dot(RedRow, YCbCr), dot(GreenRow, YCbCr), dot(BlueRow, YCbCr));
    return float4(saturate(Rgb), 1.0);
}
