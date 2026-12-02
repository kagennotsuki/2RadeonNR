#ifdef VK_MODE
[[vk::binding(0, 0)]]
#endif
Texture2D<float4> SrcMv : register(t0);

#ifdef VK_MODE
[[vk::binding(1, 0)]]
#endif
RWTexture2D<float2> DstMv : register(u1);

struct PushConsts {
    uint dstW;
    uint dstH;
    uint srcW;
    uint srcH;
    uint baseX, baseY, rectW, rectH;
    uint flipY;
};
[[vk::push_constant]] PushConsts pc;

[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pc.dstW || tid.y >= pc.dstH) return;
    float2 uv = (float2(tid.xy) + 0.5) / float2(pc.dstW, pc.dstH);
    if (pc.flipY != 0u) uv.y = 1.0 - uv.y;
    uint rw = pc.rectW > 0 ? min(pc.rectW, pc.srcW - min(pc.baseX, pc.srcW)) : pc.srcW;
    uint rh = pc.rectH > 0 ? min(pc.rectH, pc.srcH - min(pc.baseY, pc.srcH)) : pc.srcH;
    int2 sp = int2(pc.baseX, pc.baseY) +
              int2(min(uv * float2(rw, rh), float2(max(rw, 1u) - 1u, max(rh, 1u) - 1u)));
    float2 mv = SrcMv.Load(int3(sp, 0)).rg;
    if (pc.flipY != 0u) mv.y = -mv.y;
    DstMv[tid.xy] = mv;
}
