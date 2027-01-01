#version 450
// Meshlet debug fragment (Vulkan): one color per meshlet, to inspect cluster
// boundaries and cluster-LOD selection. Normal shading is RHIMainBindless.frag.

layout(location = 6) flat in uint meshletIndex;
layout(location = 0) out vec4 outColor;

// Distinct-ish color per meshlet (integer hash -> hue-ish RGB).
vec3 hashColor(uint x) {
    x = (x ^ 61u) ^ (x >> 16u);
    x *= 9u;
    x = x ^ (x >> 4u);
    x *= 0x27d4eb2du;
    x = x ^ (x >> 15u);
    return vec3(float(x & 255u), float((x >> 8u) & 255u), float((x >> 16u) & 255u)) / 255.0;
}

void main() {
    outColor = vec4(hashColor(meshletIndex), 1.0);
}
