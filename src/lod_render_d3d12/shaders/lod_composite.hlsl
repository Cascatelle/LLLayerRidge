Texture2D<float4> lodColor : register(t0);
Texture2D<float> lodDepth : register(t1);
Texture2D<float> sceneDepth : register(t2);
Texture2D<float4> hostColor : register(t3);

Texture2D<float> waterReflection : register(t4);

cbuffer CompositeConstants : register(b0) {
    row_major float4x4 inverseSceneProjection;
    row_major float4x4 inverseLodProjection;
    row_major float4x4 sceneProjection;
    float4 viewport;
    float sceneClearValue;
    float viewEpsilon;
    uint depthFlags;
    float fogEnd;
    float4 fogColorStart;
    float outputRadianceScale;
};

static const uint HasSceneDepth = 1u;
static const uint SceneReverseZ = 2u;
static const uint ClearDepthOnly = 4u;
static const uint RightHanded = 8u;
static const uint OutputSrgbEncode = 16u;
static const uint UseHostSkyFog = 32u;
static const uint FlipHostTexturesY = 64u;

float4 VSMain(uint index : SV_VertexID) : SV_Position {
    float2 uv = float2((index << 1u) & 2u, index & 2u);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float viewSpaceZ(float2 ndc, float depth, float4x4 inverseProjection) {
    float4 view = mul(float4(ndc, depth, 1.0), inverseProjection);
    return view.w == 0.0 ? 3.402823e38 : abs(view.z / view.w);
}

float4 encodeOutput(float4 color) {
    color.rgb *= outputRadianceScale;
    if ((depthFlags & OutputSrgbEncode) != 0u && color.a > 0.0) {
        color.rgb = pow(max(color.rgb / color.a, 0.0), 1.0 / 2.2) * color.a;
    }
    return color;
}

float4 PSMain(float4 position : SV_Position) : SV_Target0 {
    float2 local = position.xy - viewport.xy;
    int2 pixel = int2(local);
    float lod = lodDepth.Load(int3(pixel, 0));
    if (lod <= 0.0) {
        discard;
    }
    bool background = false;
    float2 ndc = local / viewport.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    int2 hostPixel = int2(position.xy);
    if ((depthFlags & FlipHostTexturesY) != 0u) {
        hostPixel.y = int(viewport.y + viewport.w) - 1 - hostPixel.y;
    }
    if ((depthFlags & HasSceneDepth) != 0u) {
        float scene = sceneDepth.Load(int3(hostPixel, 0));
        background = (depthFlags & SceneReverseZ) != 0u
            ? scene <= sceneClearValue + 1e-6 : scene >= sceneClearValue - 1e-6;
        if (!background) {
            if ((depthFlags & ClearDepthOnly) != 0u) {
                discard;
            }
            float zLod = viewSpaceZ(ndc, lod, inverseLodProjection);
            float zScene = viewSpaceZ(ndc, scene, inverseSceneProjection);
            if (!(zLod < zScene - viewEpsilon)) {
                discard;
            }
        }
    }
    float4 color = lodColor.Load(int3(pixel, 0));
    if (background && (depthFlags & UseHostSkyFog) != 0u) {
        float4 view = mul(float4(ndc, lod, 1.0), inverseLodProjection);
        float distance = length(view.xyz / view.w);
        float fog = saturate((distance - fogColorStart.w) / max(fogEnd - fogColorStart.w, 0.001));
        fog = 1.0 - exp2(-5.5 * fog * fog);
        float3 sky = hostColor.Load(int3(hostPixel, 0)).rgb;
        if ((depthFlags & OutputSrgbEncode) != 0u) {
            sky = pow(max(sky, 0.0), 2.2);
        }
        color.rgb = max(color.rgb + (sky - fogColorStart.rgb) * (fog * color.a), 0.0);
        float aerial = 0.10 * smoothstep(0.8 * fogColorStart.w, 3.2 * fogColorStart.w, distance);
        float reflection = waterReflection.Load(int3(pixel, 0));
        aerial += (1.0 - aerial) * reflection * lerp(0.34, 0.72, smoothstep(64.0, 480.0, distance));
        color.rgb = lerp(color.rgb, sky * color.a, aerial);
    }
    return encodeOutput(color);
}

struct HwDepthOut {
    float4 color : SV_Target0;
    float depth : SV_Depth;
};

HwDepthOut PSMainHwDepth(float4 position : SV_Position) {
    float2 local = position.xy - viewport.xy;
    int2 pixel = int2(local);
    float lod = lodDepth.Load(int3(pixel, 0));
    if (lod <= 0.0) {
        discard;
    }
    float2 ndc = local / viewport.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float zLod = viewSpaceZ(ndc, lod, inverseLodProjection) + viewEpsilon;
    float depthSign = (depthFlags & RightHanded) != 0u ? -1.0 : 1.0;
    float4 clip = mul(float4(0.0, 0.0, depthSign * zLod, 1.0), sceneProjection);
    HwDepthOut output;
    output.color = encodeOutput(lodColor.Load(int3(pixel, 0)));
    output.depth = clamp(clip.z / clip.w, 0.0, 0.999998);
    return output;
}
