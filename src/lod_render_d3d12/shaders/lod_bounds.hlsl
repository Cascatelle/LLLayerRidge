cbuffer Frame : register(b0) { row_major float4x4 viewProjection; };
cbuffer Bounds : register(b1) { float4 boxMin; float4 boxMax; };

float4 VSMain(uint vertex : SV_VertexID) : SV_Position {
    static const uint corners[36] = {
        0,2,6, 0,6,4, 1,5,7, 1,7,3,
        0,4,5, 0,5,1, 2,3,7, 2,7,6,
        0,1,3, 0,3,2, 4,6,7, 4,7,5
    };
    uint corner = corners[vertex];
    float3 pos = float3((corner & 1) ? boxMax.x : boxMin.x,
                        (corner & 2) ? boxMax.y : boxMin.y,
                        (corner & 4) ? boxMax.z : boxMin.z);
    return mul(float4(pos,1),viewProjection);
}
