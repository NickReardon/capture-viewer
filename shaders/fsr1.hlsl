// AMD FidelityFX Super Resolution 1 (FSR 1) passes for the upscale path (ADR 0007).
// Compiled twice by tools/compile_shaders.sh into src/present_shaders.h:
//   -D FSR1_EASU: edge adaptive upscale from the RGB copy of the frame to the fit size.
//   -D FSR1_RCAS: sharpening of the EASU output, drawn into the fit rectangle of the window.
// Both use VertexMain from present.hlsl, so the fragment input matches its output.
// The algorithm is AMD's, from the unmodified headers in third_party/ffx (MIT, see LICENSE.txt there).
//
// SDL_GPU binding rules: fragment textures and samplers in space2, fragment uniforms in space3.

#define A_GPU 1
#define A_HLSL 1
#include "third_party/ffx/ffx_a.h"

struct VertexOutput
{
    float2 TexCoord : TEXCOORD0;
    float4 Position : SV_Position;
};

#ifdef __spirv__
#define COMBINED_IMAGE_SAMPLER [[vk::combinedImageSampler]]
#else
#define COMBINED_IMAGE_SAMPLER
#endif

COMBINED_IMAGE_SAMPLER Texture2D<float4> SourceTexture : register(t0, space2);
COMBINED_IMAGE_SAMPLER SamplerState SourceSampler : register(s0, space2);

#if defined(FSR1_EASU)

// Filled on the CPU by render_compute_easu_constants, the same values as AMD's FsrEasuCon.
cbuffer EasuConstants : register(b0, space3)
{
    uint4 EasuConstant0;
    uint4 EasuConstant1;
    uint4 EasuConstant2;
    uint4 EasuConstant3;
};

#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p)
{
    return SourceTexture.GatherRed(SourceSampler, p, int2(0, 0));
}
AF4 FsrEasuGF(AF2 p)
{
    return SourceTexture.GatherGreen(SourceSampler, p, int2(0, 0));
}
AF4 FsrEasuBF(AF2 p)
{
    return SourceTexture.GatherBlue(SourceSampler, p, int2(0, 0));
}
#include "third_party/ffx/ffx_fsr1.h"

// Drawn with the viewport at the target's origin, so the pixel position is the output position.
float4 FragmentMain(VertexOutput Input) : SV_Target0
{
    AF3 Color;
    FsrEasuF(Color, AU2(Input.Position.xy), EasuConstant0, EasuConstant1, EasuConstant2, EasuConstant3);
    return float4(Color, 1.0);
}

#elif defined(FSR1_RCAS)

cbuffer RcasConstants : register(b0, space3)
{
    // x: sharpness as a linear factor, AMD's FsrRcasCon value. y, z, w unused.
    uint4 RcasConstant;
    // xy: top-left of the fit rectangle in the window. zw: last valid texel of the EASU output, which
    // can be smaller than its texture.
    int4 RcasRegion;
};

#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p)
{
    // Clamp to the EASU output, the edge behavior AMD's sample gets from an exactly sized texture.
    return SourceTexture.Load(int3(clamp(p, int2(0, 0), RcasRegion.zw), 0));
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b)
{
}
#include "third_party/ffx/ffx_fsr1.h"

float4 FragmentMain(VertexOutput Input) : SV_Target0
{
    AF3 Color;
    FsrRcasF(Color.r, Color.g, Color.b, AU2(int2(Input.Position.xy) - RcasRegion.xy), RcasConstant);
    return float4(Color, 1.0);
}

#else
#error Define FSR1_EASU or FSR1_RCAS
#endif
