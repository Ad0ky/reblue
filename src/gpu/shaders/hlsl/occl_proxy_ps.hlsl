// Occlusion proxy (gpu/occlusion_proxy.cpp): a rectangle drawn in front of an
// object with the depth test on, counted by the GPU's fragment shader
// invocations. [earlydepthstencil] makes that count the fragments that pass
// the depth test; the pipeline blends with ZERO/ONE, so nothing is written.
[earlydepthstencil]
float4 main(float4 pos : SV_Position) : SV_Target
{
    return float4(0.0, 0.0, 0.0, 0.0);
}
