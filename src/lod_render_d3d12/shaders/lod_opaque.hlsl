cbuffer FrameConstants : register(b0) {
    row_major float4x4 viewProjection;
    float4 fogColorStart;
    float4 fogEndPadding;
    float4 sunAndSkyLight;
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
    float4 color : COLOR;
};

VertexOutput VSMain(VertexInput input) {
    VertexOutput output;
    float3 local = float3(input.positionAndLight.xyz);
    local.xz *= originAndScale.w;
    output.relativePosition = local + originAndScale.xyz;
    output.position = mul(float4(output.relativePosition, 1.0), viewProjection);
    output.normal = input.normal.xyz;
    uint packed = uint(input.positionAndLight.w);
    output.light = float2(packed & 15u, (packed >> 4u) & 15u) / 15.0;
    output.color = input.color;
    return output;
}

float4 PSMain(VertexOutput input) : SV_Target0 {
    clip(input.color.a - 0.5 / 255.0);
    const float3 sunDirection = normalize(sunAndSkyLight.xyz);
    float sun = saturate(dot(input.normal, sunDirection));
    float3 lighting = fogEndPadding.y + input.light.x * sunAndSkyLight.w *
        (0.34 + 0.48 * sun * step(0.0, sunDirection.y))
        + input.light.y * float3(0.70, 0.48, 0.28);
    float fog = saturate((length(input.relativePosition) - fogColorStart.w) /
                         max(fogEndPadding.x - fogColorStart.w, 0.001));
    float3 rgb = lerp(input.color.rgb * lighting, fogColorStart.rgb, fog);
    return float4(rgb * input.color.a, input.color.a);
}
