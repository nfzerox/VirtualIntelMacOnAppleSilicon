// Shaders for the bundled Apple silicon PVG donor (Runtime/Donor/ParavirtualizedGraphics.framework).
//
// The macOS 26.6 donor's own default.metallib is Metal 4.0 / AIR 2.8. macOS 15 Metal rejects it
// ("language version 4.0 is not supported on this OS"), -[_PGDevice setupBlitPipelines] then fails
// and PGNewDeviceWithDescriptor returns nil, so no PVG guest could start on a macOS 15 host.
// These are the same five functions, reconstructed from the donor's AIR: names, argument bindings,
// the 96-byte properties struct and both constexpr samplers match it, and on a macOS 15 host the
// output is bit-identical to the system PVG shaders. Packaging installs default.metallib, built with:
//   xcrun metal -std=metal3.1 -mmacosx-version-min=14.0 -c PVGDonorShaders.metal -o PVGDonorShaders.air
//   xcrun metallib PVGDonorShaders.air -o default.metallib
#include <metal_stdlib>
using namespace metal;

typedef struct {
    float4x3 colorMatrix;
    struct { float red, green, blue; } gammaTableSlopeAtZero;
    struct { float red, green, blue; } gammaTableSlopeAtOne;
} PGDisplayFragmentShaderProperties_t;

struct VertexOut {
    float4 pos [[position]];
    float2 tex;
};

kernel void BlitInRGB_2P_XR10_A8(texture2d<half, access::read> srcColor [[texture(0)]],
                                 texture2d<half, access::read> srcAlpha [[texture(1)]],
                                 texture2d<half, access::write> dst [[texture(2)]],
                                 uint2 index [[thread_position_in_grid]],
                                 uint2 size [[threads_per_grid]])
{
    half4 c = srcColor.read(index);
    half4 a = srcAlpha.read(index);
    dst.write(half4(c.rgb, a.r), index);
}

kernel void BlitOutRGB_2P_XR10_A8(texture2d<half, access::read> src [[texture(0)]],
                                  texture2d<half, access::write> dstColor [[texture(1)]],
                                  texture2d<half, access::write> dstAlpha [[texture(2)]],
                                  uint2 index [[thread_position_in_grid]])
{
    half4 c = src.read(index);
    dstColor.write(half4(c.rgb, 0.0h), index);
    dstAlpha.write(half4(c.a), index);
}

vertex VertexOut displayPresentVertex(constant float4 *pos [[buffer(0)]],
                                      constant float2 *tex [[buffer(1)]],
                                      uint vid [[vertex_id]])
{
    VertexOut out;
    out.pos = pos[vid];
    out.tex = tex[vid];
    return out;
}

constexpr sampler kGammaSampler(coord::normalized, filter::nearest, address::clamp_to_edge);
constexpr sampler kImageSampler(coord::normalized, filter::linear, address::clamp_to_edge);

static inline float gammaLookup(texture1d_array<float, access::sample> table, uint channel,
                                float x, float slopeAtZero, float slopeAtOne)
{
    if (x >= 0.0f && x < 1.0f) {
        return table.sample(kGammaSampler, x, channel).r;
    } else if (x >= 1.0f) {
        return table.sample(kGammaSampler, 1.0f, channel).r + slopeAtOne * (x - 1.0f);
    }
    return table.sample(kGammaSampler, 0.0f, channel).r + x * slopeAtZero;
}

fragment float4 displayPresentFragmentWithGammaTableAndColorMatrix(
    VertexOut in [[stage_in]],
    texture2d<float, access::sample> tex [[texture(0)]],
    texture1d_array<float, access::sample> gammaTable [[texture(1)]],
    constant PGDisplayFragmentShaderProperties_t *properties [[buffer(0)]])
{
    float4 c = tex.sample(kImageSampler, in.tex);
    float r = gammaLookup(gammaTable, 0, c.r, properties->gammaTableSlopeAtZero.red, properties->gammaTableSlopeAtOne.red);
    float g = gammaLookup(gammaTable, 1, c.g, properties->gammaTableSlopeAtZero.green, properties->gammaTableSlopeAtOne.green);
    float b = gammaLookup(gammaTable, 2, c.b, properties->gammaTableSlopeAtZero.blue, properties->gammaTableSlopeAtOne.blue);
    return float4(properties->colorMatrix * float4(r, g, b, 1.0f), 1.0f);
}

fragment float4 displayPresentFragment(VertexOut in [[stage_in]],
                                       texture2d<float, access::sample> tex [[texture(0)]])
{
    return tex.sample(kImageSampler, in.tex);
}
