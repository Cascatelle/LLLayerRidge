Texture2D<float4> lodColor : register(t0);
Texture2D<float> lodDepth : register(t1);
Texture2D<float> sceneDepth : register(t2);

cbuffer CompositeConstants : register(b0) {
    row_major float4x4 inverseSceneProjection;
    row_major float4x4 inverseLodProjection;
    float4 viewport;
    float sceneClearValue;
    float viewEpsilon;
    uint depthFlags;
    uint padding;
};

static const uint HasSceneDepth = 1u;
static const uint SceneReverseZ = 2u;
static const uint ClearDepthOnly = 4u;

float4 VSMain(uint index : SV_VertexID) : SV_Position {
    float2 uv = float2((index << 1u) & 2u, index & 2u);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float viewSpaceZ(float2 ndc, float depth, float4x4 inverseProjection) {
    float4 view = mul(float4(ndc, depth, 1.0), inverseProjection);
    return view.w == 0.0 ? 3.402823e38 : abs(view.z / view.w);
}

float4 PSMain(float4 position : SV_Position) : SV_Target0 {
    float2 local = position.xy - viewport.xy;
    int2 pixel = int2(local);
    float lod = lodDepth.Load(int3(pixel, 0));
    if (lod <= 0.0) {
        discard;
    }
    if ((depthFlags & HasSceneDepth) != 0u) {
        float scene = sceneDepth.Load(int3(int2(position.xy), 0));
        bool background = (depthFlags & SceneReverseZ) != 0u
            ? scene <= sceneClearValue : scene >= sceneClearValue;
        if (!background) {
            if ((depthFlags & ClearDepthOnly) != 0u) {
                discard;
            }
            float2 ndc = local / viewport.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
            float zLod = viewSpaceZ(ndc, lod, inverseLodProjection);
            float zScene = viewSpaceZ(ndc, scene, inverseSceneProjection);
            if (!(zLod < zScene - viewEpsilon)) {
                discard;
            }
        }
    }
    return lodColor.Load(int3(pixel, 0));
}
