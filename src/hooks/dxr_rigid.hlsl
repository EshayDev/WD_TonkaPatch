// Facetted shadow depth pass only. Keep input register order, even for
// attributes not read by the opaque permutation: WD1 reuses its input layout.
struct Vertex {
    int4 position : POSITION;
    int4 uv : TEXCOORD2;
    float4 normal : NORMAL;
    float4 edge : COLOR1;
    float3 translation : TEXCOORD4;
    float2 rotation : TEXCOORD5;
    float4 extra : TEXCOORD8;
    int2 angle : TEXCOORD3;
};
struct Raster {
    float4 position : SV_Position;
#if ALPHA
    float2 uv : albedoUV;
#endif
    float2 planes : SV_ClipDistance;
};
cbuffer Camera : register(b0) {float4 camera[57];}
cbuffer Geometry : register(b1) {float4 geometry[4];}
cbuffer Material : register(b2) {float4 material[24];}
cbuffer Filter : register(b13) {float3 eye;}
StructuredBuffer<uint4> covered : register(t15);

bool replaced(float3 origin, float2 rotation) {
    float3 delta = origin-eye;
    if (!(dot(delta,delta)<10000)) return false;
    uint2 sc = uint2(int2(round(clamp(rotation,-1,1)*32767))) & 65535;
    uint4 key = uint4(asuint(origin), sc.x | (sc.y<<16));
    uint slot = (key.x*73856093u ^ key.y*19349663u ^ key.z*83492791u ^ key.w);
    slot ^= slot>>16;
    [loop] for (uint i=0;i<32;i++) {
        uint4 entry = covered[(slot+i)&32767];
        if (!entry.w) return false;
        if (all(entry==key)) return true;
    }
    return false;
}

Raster main(Vertex v) {
    Raster result = (Raster)0;
    [branch] if (replaced(v.translation,v.rotation)) {
        result.position.w = 1;
        result.planes = -1;
        return result;
    }
    float3 local = float3(v.position.xyz)*geometry[2].y+geometry[2].x;
    float2 bevel = local.y*tan(float2(v.angle)*4.79383634228725e-5)+.001;
    float x = (local.x-v.edge.y*bevel.x)+v.edge.x*bevel.y;
    float3 world = v.translation + float3(x*v.rotation.y-local.y*v.rotation.x,
                                          x*v.rotation.x+local.y*v.rotation.y,
                                          local.z*1.0001);
    float4 relative = float4(world-camera[36].xyz,1);
    float2 xy = float2(dot(camera[0],relative),dot(camera[1],relative));
    float z = max(dot(camera[2],relative),camera[46].w);
    z *= z; z *= z; z *= z;
    result.position = float4(float3(xy,z)*camera[55].x,dot(xy,camera[55].zw)+camera[55].y);
    result.planes = float2(dot(result.position.xy,camera[56].xy),dot(result.position.xy,camera[56].zw));
#if ALPHA
    float4 base = (float4(v.uv)*geometry[3].zwzw+geometry[3].xyxy)*material[4];
    result.uv = base.xy+base.zw;
    result.uv.x += (local.x-x)*saturate(v.edge.x+v.edge.y)*material[23].z;
#endif
    return result;
}
