#include <metal_stdlib>
using namespace metal;
#include "Res/shaders/3d_common.metal"

// GPU-driven meshlet rendering: instance cull (Metal backend). Mirror of
// MeshletCull.comp: one thread per instance, tested against one view, appends
// one task record per 32 meshlets of every survivor to the single- or
// double-sided list, so a whole geometry pass is one indirect mesh draw per
// list however many instances the scene holds.

struct CullParams {
    uint viewIndex;        // 0 = camera, 1..4 = shadow views
    uint instanceCount;
    uint doubleSidedBase;  // first record of the double-sided list
    uint _pad;
};

struct OccParams {
    uint occlusionEnabled;
    uint hizMipCount;
    float2 hizSize;        // mip-0 dimensions in texels
};

constant uint kMeshletsPerTask = 32u;

// Same test as 3d_gpu_cull.metal: conservative, any doubt keeps the instance.
static bool occludedByHiZ(float4x4 viewProj, float3 aabbMin, float3 aabbMax,
                          texture2d<float> hiz, sampler hizSampler, constant OccParams& occ) {
    float2 uvMin = float2(1.0);
    float2 uvMax = float2(0.0);
    float minDepth = 1.0;
    for (int i = 0; i < 8; ++i) {
        float3 corner = float3((i & 1) != 0 ? aabbMax.x : aabbMin.x,
                               (i & 2) != 0 ? aabbMax.y : aabbMin.y,
                               (i & 4) != 0 ? aabbMax.z : aabbMin.z);
        float4 clip = viewProj * float4(corner, 1.0);
        if (clip.w <= 0.0) return false;  // crosses the near plane -> keep
        float3 ndc = clip.xyz / clip.w;
        float2 uv = ndc.xy * 0.5 + 0.5;
        uvMin = min(uvMin, uv);
        uvMax = max(uvMax, uv);
        minDepth = min(minDepth, ndc.z);
    }
    uvMin = clamp(uvMin, 0.0, 1.0);
    uvMax = clamp(uvMax, 0.0, 1.0);
    float2 hMin = float2(uvMin.x, 1.0 - uvMax.y);
    float2 hMax = float2(uvMax.x, 1.0 - uvMin.y);
    float2 sizePx = (hMax - hMin) * occ.hizSize;
    float lvl = clamp(ceil(log2(max(max(sizePx.x, sizePx.y), 1.0))), 0.0, float(occ.hizMipCount - 1u));
    float o = hiz.sample(hizSampler, hMin, level(lvl)).r;
    o = max(o, hiz.sample(hizSampler, float2(hMax.x, hMin.y), level(lvl)).r);
    o = max(o, hiz.sample(hizSampler, float2(hMin.x, hMax.y), level(lvl)).r);
    o = max(o, hiz.sample(hizSampler, hMax, level(lvl)).r);
    return minDepth > o;
}

// Entry point must be named computeMain (RHI Metal compute convention).
kernel void computeMain(
    device const MeshletView*  views      [[buffer(0)]],
    device const InstanceData* instances  [[buffer(1)]],
    // Two uint4 headers {groupsX, groupsY, groupsZ, count} — xyz is the indirect
    // mesh draw — then the records {instanceID, first meshlet, meshlet count, 0}.
    device uint*               taskData   [[buffer(2)]],
    constant CullParams&       params     [[buffer(3)]],
    constant OccParams&        occ        [[buffer(4)]],
    texture2d<float>           hiz        [[texture(4)]],
    sampler                    hizSampler [[sampler(4)]],
    uint                       id         [[thread_position_in_grid]]
) {
    if (id >= params.instanceCount) return;

    device const InstanceData& inst = instances[id];
    device const MeshletView& view = views[params.viewIndex];
    uint count = inst.meshletCount & kInstanceMeshletCountMask;
    if (count == 0u) return;
    if (params.viewIndex != 0u && (inst.meshletCount & kInstanceCastShadow) == 0u) return;
    for (int i = 0; i < 6; ++i) {
        float4 plane = view.frustumPlanes[i];
        if (dot(plane.xyz, inst.boundingSphere.xyz) + plane.w < -inst.boundingSphere.w) return;
    }
    if (occ.occlusionEnabled != 0u &&
        occludedByHiZ(view.viewProj, float3(inst.AABBMin), float3(inst.AABBMax), hiz, hizSampler, occ)) return;

    uint list = (inst.meshletCount & kInstanceDoubleSided) != 0u ? 1u : 0u;
    uint base = list == 0u ? 2u : params.doubleSidedBase;
    uint records = (count + kMeshletsPerTask - 1u) / kMeshletsPerTask;
    device atomic_uint* header = reinterpret_cast<device atomic_uint*>(taskData + list * 4u);
    uint first = atomic_fetch_add_explicit(header + 3, records, memory_order_relaxed);
    atomic_fetch_max_explicit(header + 1, (first + records + kTaskGridWidth - 1u) / kTaskGridWidth,
                              memory_order_relaxed);
    for (uint r = 0u; r < records; ++r) {
        uint done = r * kMeshletsPerTask;
        device uint* record = taskData + (base + first + r) * 4u;
        record[0] = id;
        record[1] = inst.meshletOffset + done;
        record[2] = min(count - done, kMeshletsPerTask);
        record[3] = 0u;
    }
}
