// Reconstruct the executing deferred draw's camera, not the next camera
// the CPU may already be building. The bridge's third input carries these
// constants instead of motion vectors. No CPU readback or previous-frame data.
cbuffer Viewport : register(b1) { float4 view[37]; }
cbuffer LightData : register(b2) { float4 light[46]; }
cbuffer DeferredLightingCommon : register(b3) { float4 screen[5]; }
Texture2D<float> sceneDepth : register(t0);
RWTexture2D<float> depth : register(u0);
RWTexture2D<float> params : register(u1);
Buffer<float4> positions : register(t1);

// The atlas stream has its own resolution-independent shared texture.
RWTexture2D<float> vehicleData : register(u2);
[numthreads(64,1,1)]
void packVehicles(uint3 id : SV_DispatchThreadID) {
    uint w,h,n;
    vehicleData.GetDimensions(w,h);
    positions.GetDimensions(n);
    uint stride = w/4;
    if (id.x >= n || id.x >= stride*h) return;
    uint2 p = uint2(4*(id.x%stride),id.x/stride);
    float4 v = positions[id.x];
    [unroll] for (uint i=0;i<4;++i) vehicleData[p+uint2(i,0)] = v[i];
}

// Each job owns up to 256 whole triangles in one draw. The chain lists
// earlier equal-sized draws, not previous frames or other poses of a mesh.
cbuffer Candidates : register(b0) {
    uint4 draws[512];  // first vertex, exclusive end, previous index + 1, unused
    uint4 jobs[3584];  // first vertex of job, draw index, unused, unused
}
Buffer<uint4> rawPositions : register(t2);

[numthreads(256,1,1)]
void packUnique(uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
    uint2 job = jobs[group.x].xy;
    uint3 draw = draws[job.y].xyz;
    uint first = job.x + 3*lane;
    if (first >= draw.y) return;
    uint4 a = rawPositions[first], b = rawPositions[first+1], c = rawPositions[first+2];
    uint prior = draw.z;
    // Bound work in a fleet of identical models. Missing a duplicate is safe.
    [loop] for (uint i=0;i<8 && prior;i++) {
        uint3 other = draws[prior-1].xyz;
        uint at = other.x + (first-draw.x);
        prior = other.z;
        [branch] if (any(a!=rawPositions[at])) continue;
        if (all(b==rawPositions[at+1]) && all(c==rawPositions[at+2])) {
            a.w = asuint(-1.0f); // Only the first corner carries the inactive marker.
            break;
        }
    }
    uint w,h;
    vehicleData.GetDimensions(w,h);
    [unroll] for (uint j=0;j<3;j++) {
        uint index = first+j;
        uint2 p = uint2(4*(index%(w/4)),index/(w/4));
        float4 v = asfloat(j==0 ? a : (j==1 ? b : c));
        [unroll] for (uint k=0;k<4;k++) vehicleData[p+uint2(k,0)] = v[k];
    }
}

[numthreads(8,8,1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint2 size;
    depth.GetDimensions(size.x,size.y);
    if (any(id.xy >= size)) return;
    depth[id.xy] = sceneDepth[id.xy];
    if (any(id.xy)) return;

    // DeferredLightingBase: view position = -W * float3(uv,1).
    float2 halfSize = float2(size)*.5;
    float2 centre = (halfSize*screen[4].xy + screen[3].xy)*screen[2].xy + screen[2].zw;
    float2 scale = halfSize*screen[4].xy*screen[2].xy;
    // The deferred UV transform can describe a centred frustum even when
    // rasterization was jittered. Unproject clip (0,0,z,1) with this draw's
    // inverse projection. Replace the centre, don't add jitter a second time.
    float2 diagonal = float2(view[12].x,view[13].y);
    float2 offset = float2(view[12].w,view[13].w);
    float2 jitter = -offset/diagonal*float2(halfSize.x,-halfSize.y);
    bool perspective = abs(view[14].w+1)<1e-5 &&
                       all(abs(float4(view[12].yz,view[13].xz))<1e-5) &&
                       all(diagonal>0) && all(abs(diagonal-float2(-scale.x,scale.y))<1e-4) &&
                       all(abs(jitter)<=1) && all(abs(centre/diagonal*halfSize)<=1);
    bool useProjection = perspective && any(abs(jitter)>.0001);
    if (useProjection) {
        centre = -offset;
        scale = float2(-diagonal.x,diagonal.y);
    }
    float3x3 rotation = float3x3(view[27].xyz,view[28].xyz,view[29].xyz);
    float3 dx = mul(rotation,float3(-scale.x,0,0));
    float3 dy = mul(rotation,float3(0,scale.y,0));
    float3 dir = mul(rotation,-float3(centre,1));
    // W = -(z * invProj[2].z + invProj[2].w) / (z * invProj[3].z + invProj[3].w).
    float2 ab = -float2(view[15].w,view[14].w)/view[15].z;
    float3 sun = -light[44].xyz;
    bool valid = abs(view[14].z)<1e-5 && ab.y<0 && abs(ab.x-1)<.01 &&
                 abs(dot(dir,dir)-1)<.02 && dot(dx,dx)>.001 && dot(dy,dy)>.001 &&
                 abs(dot(sun,sun)-1)<.02 && sun.z>0;
    float3 values[5] = {view[36].xyz,dx,dy,dir,sun};
    [unroll] for (uint i=0;i<5;++i)
        [unroll] for (uint j=0;j<3;++j) params[uint2(i*3+j,0)] = values[i][j];
    params[uint2(15,0)] = ab.x;
    params[uint2(16,0)] = ab.y;
    // Direct intensity = probe.a * factor.x + factor.y. Choose the darker
    // endpoint even if a variant stores occlusion instead of visibility.
    params[uint2(17,0)] = valid ? sign(light[29].x) : 0;
    params[uint2(18,0)] = light[29].x;
    params[uint2(19,0)] = light[29].y;
    params[uint2(20,0)] = jitter.x;
    params[uint2(21,0)] = jitter.y;
    params[uint2(22,0)] = useProjection ? 1 : 0;
}
