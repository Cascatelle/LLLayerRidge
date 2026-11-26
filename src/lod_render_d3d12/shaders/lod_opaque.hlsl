cbuffer FrameConstants : register(b0) {
    row_major float4x4 viewProjection;
    float4 fogColorStart;
    float4 fogEndPadding;
    float4 sunAndSkyLight;
    float4 reflectionSky;
};

cbuffer TileConstants : register(b1) {
    float4 originAndScale;
};

struct VertexInput {
    int4 positionAndLight : POSITION;
    float4 normal : NORMAL;
    float4 color : COLOR;
};

struct VertexOutput {
    float4 position : SV_Position;
    float3 relativePosition : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 light : TEXCOORD2;
    float3 voxelPosition : TEXCOORD3;
    nointerpolation uint isWater : TEXCOORD4;
    float4 color : COLOR;
};

VertexOutput VSMain(VertexInput input) {
    VertexOutput output;
    float3 local = float3(input.positionAndLight.xyz);
    local.xz *= originAndScale.w;
    output.voxelPosition = local;
    output.relativePosition = local + originAndScale.xyz;
    output.position = mul(float4(output.relativePosition, 1.0), viewProjection);
    output.normal = input.normal.xyz;
    uint packed = uint(input.positionAndLight.w);
    output.isWater = packed & 256u;
    output.light = float2(packed & 15u, (packed >> 4u) & 15u) / 15.0;
    output.color = input.color;
    return output;
}

struct TerrainOutput {
    float4 color : SV_Target0;
    float reflection : SV_Target1;
};

TerrainOutput PSMain(VertexOutput input) {
    clip(input.color.a - 0.5 / 255.0);
    const float3 sunDirection = normalize(sunAndSkyLight.xyz);
    float sun = saturate(dot(input.normal, sunDirection));
    float direction = dot(abs(input.normal.xz), float2(0.72, 0.84)) +
                      max(input.normal.y, 0.0) + max(-input.normal.y, 0.0) * 0.55;
    float hemi = 0.5 + 0.5 * input.normal.y;
    float3 sky = lerp(float3(0.22,0.24,0.27), float3(0.34,0.37,0.42), hemi);
    float3 lighting = direction * (fogEndPadding.y + input.light.x * sunAndSkyLight.w *
        (sky + float3(0.51,0.47,0.42) * sun * step(0.0, sunDirection.y)))
        + input.light.y * float3(0.70, 0.48, 0.28);
    // Every tile origin is divisible by 32. This periodic lattice therefore stays
    // aligned across tiles, camera rebases and LOD transitions.
    uint3 cell = uint3(int3(floor(input.voxelPosition - input.normal * 0.01))) & 31u;
    uint hash = cell.x * 73856093u ^ cell.y * 19349663u ^ cell.z * 83492791u;
    hash = (hash ^ (hash >> 16u)) * 2246822519u;
    float footprint = length(fwidth(input.voxelPosition));
    float strength = (1.0 - smoothstep(0.35,1.3,footprint)) *
                     (1.0 - smoothstep(120.0,480.0,length(input.relativePosition)));
    lighting *= 1.0 + (float(hash >> 24u) / 127.5 - 1.0) * 0.05 * strength;
    float fog = saturate((length(input.relativePosition) - fogColorStart.w) /
                         max(fogEndPadding.x - fogColorStart.w, 0.001));
    fog = 1.0 - exp2(-5.5 * fog * fog);
    float3 rgb = lerp(input.color.rgb * lighting, fogColorStart.rgb, fog);
    TerrainOutput output;
    float cosine = saturate(dot(input.normal, -input.relativePosition / max(length(input.relativePosition),0.001)));
    float fresnel = input.isWater ? 0.02 + 0.98 * pow(1.0 - cosine, 5.0) : 0.0;
    rgb = lerp(rgb, reflectionSky.rgb, fresnel * 0.52 * (1.0 - fog));
    output.color = float4(rgb * input.color.a, input.color.a);
    output.reflection = fresnel * input.color.a;
    return output;
}
