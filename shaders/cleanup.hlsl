// Cleanup passes: compute shaders that run on the luma and chroma planes after upload, before the
// YCbCr to RGB conversion and any upscaling (issue #56). Each reads one plane and writes a 16-bit plane
// of the same size, so later passes and the present pass never see re-quantized 8-bit values.
// Compiled offline by tools/compile_shaders.sh into src/present_shaders.h, once per pass and once per
// channel count (1 = luma, 2 = interleaved Cb and Cr):
// - CLEANUP_EDGE: smooths small steps across 8x8 JPEG block boundaries.
// - CLEANUP_DCT: shifted-DCT requantization (Nosratinia, "Embedded post-processing for enhancement of
//   compressed images", 1999). Every 8x8 block at each grid shift is transformed, coefficients below
//   half a quantization step of the frame's own JPEG table are dropped, and the shifted results are
//   averaged. Written from the paper, not from FFmpeg's spp filter, which is GPL (ADR 0002).
// - CLEANUP_TEMPORAL: blends each pixel with the previous output where a 3x3 local mean says nothing
//   moved. Past frames only, so no added latency (ADR 0003).
//
// SDL_GPU compute binding rules: sampled textures in space0, read-write storage textures in space1,
// uniforms in space2. Values are in 0-1 texture units throughout.

#ifdef __spirv__
#define COMBINED_IMAGE_SAMPLER [[vk::combinedImageSampler]]
#if CHANNELS == 2
#define OUTPUT_FORMAT [[vk::image_format("rg16")]]
#else
#define OUTPUT_FORMAT [[vk::image_format("r16")]]
#endif
#else
#define COMBINED_IMAGE_SAMPLER
#define OUTPUT_FORMAT
#endif

#if CHANNELS == 2
typedef float2 Sample;
#else
typedef float Sample;
#endif

COMBINED_IMAGE_SAMPLER Texture2D<Sample> SourceTexture : register(t0, space0);
COMBINED_IMAGE_SAMPLER SamplerState SourceSampler : register(s0, space0);
#ifdef CLEANUP_TEMPORAL
COMBINED_IMAGE_SAMPLER Texture2D<Sample> HistoryTexture : register(t1, space0);
COMBINED_IMAGE_SAMPLER SamplerState HistorySampler : register(s1, space0);
#endif
OUTPUT_FORMAT RWTexture2D<Sample> OutputTexture : register(u0, space1);

// Mirrors RenderCleanupConstants in render.c.
cbuffer CleanupConstants : register(b0, space2)
{
    float4 Thresholds[16]; // CLEANUP_DCT: per coefficient in natural order, half a quantization step.
    int2 PlaneSize;
    uint ShiftCount;    // CLEANUP_DCT: 8 or 64.
    float EdgeAlpha;    // CLEANUP_EDGE: largest step across a boundary that counts as a block artifact.
    float EdgeBeta;     // CLEANUP_EDGE: largest step next to the boundary, so real detail is left alone.
    float HistoryWeight;   // CLEANUP_TEMPORAL: weight of the previous output where nothing moved.
    float MotionThreshold; // CLEANUP_TEMPORAL: local mean change at which the history weight reaches 0.
    float Padding;
};

Sample LoadSource(int2 Position)
{
    return SourceTexture.Load(int3(clamp(Position, int2(0, 0), PlaneSize - 1), 0));
}

#ifdef CLEANUP_EDGE

// The value at Position after smoothing the vertical block boundary nearest to it. Pixels 0-3 of a
// block belong to its left boundary, 4-7 to its right. A boundary step under EdgeAlpha with flat
// neighbors under EdgeBeta becomes a linear ramp across the 8 pixels around it.
Sample FilterAcrossBoundary(int2 Position, int2 Axis)
{
    const int Coordinate = dot(Position, Axis);
    const int Limit = dot(PlaneSize, Axis);
    const int InBlock = Coordinate & 7;
    const bool IsBeforeBoundary = InBlock >= 4;
    const int Boundary = IsBeforeBoundary ? (Coordinate | 7) + 1 : Coordinate & ~7; // First pixel after it.
    const int Distance = IsBeforeBoundary ? 7 - InBlock : InBlock;                 // 0 = touches it.
    const Sample Value = LoadSource(Position);
    if (Boundary == 0 || Boundary >= Limit)
    {
        return Value;
    }
    const int2 Origin = Position + Axis * (Boundary - Coordinate);
    const Sample Before0 = LoadSource(Origin - Axis);
    const Sample Before1 = LoadSource(Origin - Axis * 2);
    const Sample Before2 = LoadSource(Origin - Axis * 3);
    const Sample After0 = LoadSource(Origin);
    const Sample After1 = LoadSource(Origin + Axis);
    const Sample After2 = LoadSource(Origin + Axis * 2);
    const Sample Step = After0 - Before0;
    const Sample Activity = max(max(abs(Before1 - Before0), abs(After1 - After0)), max(abs(Before2 - Before1), abs(After2 - After1)));
    const Sample Mask = step(abs(Step), EdgeAlpha) * step(Activity, EdgeBeta);
    const float Weight = (float)(4 - Distance) / 9.0;
    return Value + (IsBeforeBoundary ? 1.0 : -1.0) * Mask * Step * Weight;
}

[numthreads(8, 8, 1)]
void ComputeMain(uint3 ThreadId : SV_DispatchThreadID)
{
    const int2 Position = int2(ThreadId.xy);
    if (any(Position >= PlaneSize))
    {
        return;
    }
    // Horizontal pass first, then the vertical pass over horizontally filtered values. The vertical
    // pass recomputes the horizontal result for the 8 rows it reads instead of sharing it.
    // Ceiling: 64 texture reads per pixel, about 0.05 ms at 720p on a desktop GPU. Upgrade: a
    // groupshared tile if it ever shows up in a profile.
    const int InBlock = Position.y & 7;
    const bool IsBeforeBoundary = InBlock >= 4;
    const int Boundary = IsBeforeBoundary ? (Position.y | 7) + 1 : Position.y & ~7;
    const int Distance = IsBeforeBoundary ? 7 - InBlock : InBlock;
    const Sample Value = FilterAcrossBoundary(Position, int2(1, 0));
    if (Boundary == 0 || Boundary >= PlaneSize.y)
    {
        OutputTexture[Position] = Value;
        return;
    }
    const int2 Origin = int2(Position.x, Boundary);
    const Sample Before0 = FilterAcrossBoundary(int2(Origin.x, max(Origin.y - 1, 0)), int2(1, 0));
    const Sample Before1 = FilterAcrossBoundary(int2(Origin.x, max(Origin.y - 2, 0)), int2(1, 0));
    const Sample Before2 = FilterAcrossBoundary(int2(Origin.x, max(Origin.y - 3, 0)), int2(1, 0));
    const Sample After0 = FilterAcrossBoundary(int2(Origin.x, min(Origin.y, PlaneSize.y - 1)), int2(1, 0));
    const Sample After1 = FilterAcrossBoundary(int2(Origin.x, min(Origin.y + 1, PlaneSize.y - 1)), int2(1, 0));
    const Sample After2 = FilterAcrossBoundary(int2(Origin.x, min(Origin.y + 2, PlaneSize.y - 1)), int2(1, 0));
    const Sample Step = After0 - Before0;
    const Sample Activity = max(max(abs(Before1 - Before0), abs(After1 - After0)), max(abs(Before2 - Before1), abs(After2 - After1)));
    const Sample Mask = step(abs(Step), EdgeAlpha) * step(Activity, EdgeBeta);
    const float Weight = (float)(4 - Distance) / 9.0;
    OutputTexture[Position] = Value + (IsBeforeBoundary ? 1.0 : -1.0) * Mask * Step * Weight;
}

#endif // CLEANUP_EDGE

#ifdef CLEANUP_DCT

// One group filters a 32x24 tile. Its input is the tile plus 7 pixels on every side, enough for every
// block at any shift that covers the tile. For each shift, each of up to 20 threads takes one block of
// that shift's grid, so no two threads write the same accumulator pixel between barriers.
// Ceiling: a plain 8x8 matrix DCT (1024 multiply-adds per direction per block) and up to 1.9x more
// blocks than pixels need at tile edges, about 0.4 ms per plane at 720p with 64 shifts on an RTX 3070
// (estimate). Upgrade: a butterfly 8-point DCT, and wider tiles where groupshared memory allows.
#define TILE_WIDTH 32
#define TILE_HEIGHT 24
#define HALO 7
#define INPUT_WIDTH (TILE_WIDTH + 2 * HALO)
#define INPUT_HEIGHT (TILE_HEIGHT + 2 * HALO)
#define THREAD_COUNT 64

groupshared float InputTile[INPUT_HEIGHT * INPUT_WIDTH];
groupshared float AccumulatorTile[TILE_HEIGHT * TILE_WIDTH];
#if CHANNELS == 2
groupshared float FirstChannelTile[TILE_HEIGHT * TILE_WIDTH];
#endif

// Orthonormal 8-point DCT-II basis, Basis[Frequency * 8 + Position]. JPEG's forward DCT has the same
// scale, so its quantization steps apply to these coefficients directly.
static const float Basis[64] = {
    0.353553391, 0.353553391, 0.353553391, 0.353553391, 0.353553391, 0.353553391, 0.353553391, 0.353553391,
    0.490392640, 0.415734806, 0.277785117, 0.097545161, -0.097545161, -0.277785117, -0.415734806, -0.490392640,
    0.461939766, 0.191341716, -0.191341716, -0.461939766, -0.461939766, -0.191341716, 0.191341716, 0.461939766,
    0.415734806, -0.097545161, -0.490392640, -0.277785117, 0.277785117, 0.490392640, 0.097545161, -0.415734806,
    0.353553391, -0.353553391, -0.353553391, 0.353553391, 0.353553391, -0.353553391, -0.353553391, 0.353553391,
    0.277785117, -0.490392640, 0.097545161, 0.415734806, -0.415734806, -0.097545161, 0.490392640, -0.277785117,
    0.191341716, -0.461939766, 0.461939766, -0.191341716, -0.191341716, 0.461939766, -0.461939766, 0.191341716,
    0.097545161, -0.277785117, 0.415734806, -0.490392640, 0.490392640, -0.415734806, 0.277785117, -0.097545161};

// Eight shifts spread over the 8x8 grid so each row and column offset appears once.
static const int2 SparseShifts[8] = {int2(0, 0), int2(4, 4), int2(2, 6), int2(6, 2),
                                     int2(1, 3), int2(5, 7), int2(3, 1), int2(7, 5)};

float ThresholdAt(int Index)
{
    return Thresholds[Index >> 2][Index & 3];
}

// Transforms the block whose top-left input pixel is BlockOrigin (tile coordinates, may be negative),
// drops small coefficients, transforms back and adds the pixels inside the tile to the accumulator.
void FilterBlock(int2 BlockOrigin)
{
    float Block[64];
    float Temporary[64];
    [unroll] for (int Row = 0; Row < 8; ++Row)
    {
        [unroll] for (int Column = 0; Column < 8; ++Column)
        {
            Block[Row * 8 + Column] = InputTile[(BlockOrigin.y + Row + HALO) * INPUT_WIDTH + BlockOrigin.x + Column + HALO];
        }
    }
    // Forward: rows, then columns.
    [unroll] for (int Row = 0; Row < 8; ++Row)
    {
        [unroll] for (int Frequency = 0; Frequency < 8; ++Frequency)
        {
            float Sum = 0.0;
            [unroll] for (int Column = 0; Column < 8; ++Column)
            {
                Sum += Block[Row * 8 + Column] * Basis[Frequency * 8 + Column];
            }
            Temporary[Row * 8 + Frequency] = Sum;
        }
    }
    [unroll] for (int Vertical = 0; Vertical < 8; ++Vertical)
    {
        [unroll] for (int Horizontal = 0; Horizontal < 8; ++Horizontal)
        {
            float Sum = 0.0;
            [unroll] for (int Row = 0; Row < 8; ++Row)
            {
                Sum += Temporary[Row * 8 + Horizontal] * Basis[Vertical * 8 + Row];
            }
            // The DC coefficient is always kept.
            const int Index = Vertical * 8 + Horizontal;
            Block[Index] = (Index == 0 || abs(Sum) >= ThresholdAt(Index)) ? Sum : 0.0;
        }
    }
    // Inverse: columns, then rows.
    [unroll] for (int Row = 0; Row < 8; ++Row)
    {
        [unroll] for (int Horizontal = 0; Horizontal < 8; ++Horizontal)
        {
            float Sum = 0.0;
            [unroll] for (int Vertical = 0; Vertical < 8; ++Vertical)
            {
                Sum += Block[Vertical * 8 + Horizontal] * Basis[Vertical * 8 + Row];
            }
            Temporary[Row * 8 + Horizontal] = Sum;
        }
    }
    [unroll] for (int Row = 0; Row < 8; ++Row)
    {
        [unroll] for (int Column = 0; Column < 8; ++Column)
        {
            float Sum = 0.0;
            [unroll] for (int Horizontal = 0; Horizontal < 8; ++Horizontal)
            {
                Sum += Temporary[Row * 8 + Horizontal] * Basis[Horizontal * 8 + Column];
            }
            const int2 Pixel = BlockOrigin + int2(Column, Row);
            if (all(Pixel >= int2(0, 0)) && all(Pixel < int2(TILE_WIDTH, TILE_HEIGHT)))
            {
                AccumulatorTile[Pixel.y * TILE_WIDTH + Pixel.x] += Sum;
            }
        }
    }
}

[numthreads(THREAD_COUNT, 1, 1)]
void ComputeMain(uint3 GroupId : SV_GroupID, uint ThreadIndex : SV_GroupIndex)
{
    const int2 TileOrigin = int2(GroupId.xy) * int2(TILE_WIDTH, TILE_HEIGHT);
    for (int Channel = 0; Channel < CHANNELS; ++Channel)
    {
        for (uint Index = ThreadIndex; Index < INPUT_WIDTH * INPUT_HEIGHT; Index += THREAD_COUNT)
        {
            const int2 Local = int2(Index % INPUT_WIDTH, Index / INPUT_WIDTH);
            const Sample Value = LoadSource(TileOrigin - HALO + Local);
#if CHANNELS == 2
            InputTile[Index] = Channel == 0 ? Value.x : Value.y;
#else
            InputTile[Index] = Value;
#endif
        }
        for (uint Index = ThreadIndex; Index < TILE_WIDTH * TILE_HEIGHT; Index += THREAD_COUNT)
        {
            AccumulatorTile[Index] = 0.0;
        }
        GroupMemoryBarrierWithGroupSync();

        for (uint ShiftIndex = 0; ShiftIndex < ShiftCount; ++ShiftIndex)
        {
            const int2 Shift = ShiftCount == 64 ? int2(ShiftIndex & 7, ShiftIndex >> 3) : SparseShifts[ShiftIndex & 7];
            // This shift's grid lines fall where (plane position - Shift) is a multiple of 8. The first
            // block starts at or up to 7 pixels before the tile.
            const int2 FirstBlock = -(((TileOrigin - Shift) % 8 + 8) % 8);
            const int2 BlockCount = (int2(TILE_WIDTH, TILE_HEIGHT) - FirstBlock + 7) / 8;
            if ((int)ThreadIndex < BlockCount.x * BlockCount.y)
            {
                FilterBlock(FirstBlock + int2((int)ThreadIndex % BlockCount.x, (int)ThreadIndex / BlockCount.x) * 8);
            }
            GroupMemoryBarrierWithGroupSync();
        }

        const float Scale = 1.0 / (float)ShiftCount;
        for (uint Index = ThreadIndex; Index < TILE_WIDTH * TILE_HEIGHT; Index += THREAD_COUNT)
        {
            const int2 Position = TileOrigin + int2(Index % TILE_WIDTH, Index / TILE_WIDTH);
            const float Value = saturate(AccumulatorTile[Index] * Scale);
#if CHANNELS == 2
            if (Channel == 0)
            {
                FirstChannelTile[Index] = Value;
            }
            else if (all(Position < PlaneSize))
            {
                OutputTexture[Position] = float2(FirstChannelTile[Index], Value);
            }
#else
            if (all(Position < PlaneSize))
            {
                OutputTexture[Position] = Value;
            }
#endif
        }
        // The next channel reloads the input tile and clears the accumulator.
        GroupMemoryBarrierWithGroupSync();
    }
}

#endif // CLEANUP_DCT

#ifdef CLEANUP_TEMPORAL

Sample LoadHistory(int2 Position)
{
    return HistoryTexture.Load(int3(clamp(Position, int2(0, 0), PlaneSize - 1), 0));
}

[numthreads(8, 8, 1)]
void ComputeMain(uint3 ThreadId : SV_DispatchThreadID)
{
    const int2 Position = int2(ThreadId.xy);
    if (any(Position >= PlaneSize))
    {
        return;
    }
    // A 3x3 mean averages out noise, so only real change in the picture lowers the history weight.
    Sample CurrentSum = 0.0;
    Sample HistorySum = 0.0;
    [unroll] for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
    {
        [unroll] for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
        {
            CurrentSum += LoadSource(Position + int2(OffsetX, OffsetY));
            HistorySum += LoadHistory(Position + int2(OffsetX, OffsetY));
        }
    }
    const Sample Difference = abs(CurrentSum - HistorySum) / 9.0;
#if CHANNELS == 2
    const float Change = max(Difference.x, Difference.y);
#else
    const float Change = Difference;
#endif
    const float Weight = HistoryWeight * saturate(1.0 - Change / MotionThreshold);
    OutputTexture[Position] = lerp(LoadSource(Position), LoadHistory(Position), Weight);
}

#endif // CLEANUP_TEMPORAL
