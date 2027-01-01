#include "copy_common.hlsli"

Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
SamplerState     g_SamplerDescriptorHeap[]   : register(s0, space3);

float4 main(in float4 position : SV_Position, in float2 texCoord : TEXCOORD) : SV_Target
{
    float4 sampled = g_Texture2DDescriptorHeap[g_PushConstants.ResourceDescriptorIndex]
                       .Sample(g_SamplerDescriptorHeap[0], texCoord);
    // max() guards pow() against NaN on negative HDR values (source RT may be R16F).
    float3 ramp = pow(max(sampled.rgb, 0.0), g_PushConstants.Param0);
    // X360 scanout: the system reshapes the app ramp for the display before upload
    // (D3D::GammaRampCorrected 0x8246F538): for display-gamma type 2 (TV) the
    // hardware LUT is Rec709_encode(sRGB_decode(app_ramp)). Xenia measurably
    // displays the UNCORRECTED front buffer (its DC LUT stays linear), so
    // Param1 (display correction strength) blends between the two references.
#ifdef REBLUE_RECOMP_DEKO3D
    // The same curve without its six pow(), a third of this pass's work on the
    // Switch's GPU. In terms of the ramp it is three pieces: ramp * 4.5 / 12.92,
    // 4.5 * ((ramp + 0.055) / 1.055)^2.4 from 0.04045, and
    // 1.099 * ((ramp + 0.055) / 1.055)^1.08 - 0.099 from 0.14283 (lin = 0.018);
    // the last two as polynomials, at most 0.0009 of an 8-bit step away: at the
    // game's exponent (0.5) all 256 levels come out as before.
    float3 mid = ((2.82595158 * ramp + 2.30017662) * ramp + 0.153420001) * ramp + 0.00393488957;
    float3 high = ((((((0.0453271233 * ramp - 0.193334147) * ramp + 0.353519827) * ramp
                      - 0.37818405) * ramp + 0.312963754) * ramp + 0.914496839) * ramp)
                  - 0.0547874905;
    float3 corrected = select(ramp >= 0.142825681, high,
                              select(ramp >= 0.04045, mid, ramp * (4.5 / 12.92)));
#else
    float3 lin = lerp(ramp / 12.92, pow((ramp + 0.055) / 1.055, 2.4),
                      step(0.04045, ramp));
    float3 corrected = lerp(lin * 4.5, 1.099 * pow(lin, 0.45) - 0.099,
                            step(0.018, lin));
#endif
    sampled.rgb = lerp(ramp, corrected, g_PushConstants.Param1);
    return float4(sampled.rgb, 1.0);
}
