float4 VSMain(uint i : SV_VertexID) : SV_Position {
    return float4(float2((i << 1) & 2, i & 2) * float2(2,-2) + float2(-1,1), 1, 1);
}
float4 PSMain() : SV_Target { return 1; }
