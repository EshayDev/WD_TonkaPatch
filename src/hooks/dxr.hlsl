// Native sun visibility and standalone receiver diagnostics.
RaytracingAccelerationStructure scene : register(t0);
RaytracingAccelerationStructure vehicleScene : register(t4);
RWByteAddressBuffer vehicleVertices : register(u2);
Texture2D<float> depth : register(t1);
Texture2D<float4> colour : register(t2);
Texture2D<float> viewData : register(t3);
Texture2D<float> vehicleData : register(t5);
RWTexture2D<float4> target : register(u0);
RWTexture2D<float4> coverage : register(u1);
cbuffer Camera : register(b0) {
    float4 a, b, c, debugProjection, sun;
}

float3 triple(int x) {
    return float3(viewData[int2(x,0)],viewData[int2(x+1,0)],viewData[int2(x+2,0)]);
}

// Choose the depth neighbour on the same side of a silhouette. Work with
// depth differences in camera space, not differences of large world positions.
float3 tangent(int2 p, int2 step, float3 delta, float z, float t, float3 dir, float4 projection) {
    float lo = depth.Load(int3(p-step,0));
    float hi = depth.Load(int3(p+step,0));
    float slope = dot(projection.xyz,delta);
    float dl = (lo-z)+slope;
    float dh = (hi-z)-slope;
    bool left = !(hi>0 && hi<1) || (lo>0 && lo<1 && abs(dl)<abs(dh));
    float sampleZ = left ? lo : hi;
    float dt = (left ? -dl : dh)*t/projection.w;
    if (!(sampleZ>0 && sampleZ<1) || abs(dt)>min(.05,16*length(delta)))
        return 0;
    // For P = dir * W and 1/W linear over a triangle this is dP / W.
    return delta-dir*dt;
}

float3 receiverNormal(int2 p, uint2 size, float z, float t, float3 dir,
                      float3 axisX, float3 axisY, float4 projection) {
    float3 dx = tangent(p,int2(1,0),axisX*(2.0/size.x),z,t,dir,projection);
    float3 dy = tangent(p,int2(0,1),axisY*(-2.0/size.y),z,t,dir,projection);
    float3 n = cross(dx,dy);
    float n2 = dot(n,n);
    if (n2 < 1e-20) return 0;
    return n * ((dot(n,dir)>0 ? -1 : 1)*rsqrt(n2));
}

// The depth buffer and extracted facades can disagree by centimetres. Probe
// only a thin slab around the receiver; never substitute a distant surface.
float3 matchFacade(float3 receiver, float3 n) {
    if (dot(n,n)<.5 || abs(n.z)>.35) return receiver;
    const float radius = .05;
    RayDesc local;
    local.Origin = receiver + radius*n;
    local.Direction = -n;
    local.TMin = 0;
    local.TMax = 2*radius;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> probe;
    probe.TraceRayInline(scene,RAY_FLAG_NONE,2,local);
    while (probe.Proceed()) {}
    if (probe.CommittedStatus()!=COMMITTED_TRIANGLE_HIT) return receiver;
    return receiver + (radius-probe.CommittedRayT())*n;
}

// WindowLight sections have their own instance mask. They must not cast
// opaque shadows, and the deferred depth can be the recess behind a pane.
// Test only the final stretch of the camera ray, not the entire sightline.
bool windowReceiver(float3 receiver, float3 dir) {
    RayDesc local;
    local.Direction = normalize(dir);
    local.Origin = receiver - .65 * local.Direction;
    local.TMin = 0;
    local.TMax = .70;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> pane;
    pane.TraceRayInline(scene,RAY_FLAG_NONE,4,local);
    while (pane.Proceed()) {}
    return pane.CommittedStatus()==COMMITTED_TRIANGLE_HIT;
}

// Low bits count all blockers. In the diagnostic only, bit 4 also marks a
// selected caster hit. Eight samples fit without carry, even in FP16 coverage.
uint blocker(RayDesc ray, bool traceStatic) {
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    // Fixed street objects can occlude sunlight but must not attract
    // the building-only facade correction or enter its caster lookup.
    bool staticHit = false;
    if (traceStatic) {
        q.TraceRayInline(scene,RAY_FLAG_NONE,2|8,ray);
        while (q.Proceed()) {}
        staticHit = q.CommittedStatus()==COMMITTED_TRIANGLE_HIT;
        // F23 isolates fixed props with dynamics native. Test mask 8 alone
        // even under building shade; never count the overlap twice.
        if (sun.w==2 && b.x==2 && staticHit) {
            q.TraceRayInline(scene,RAY_FLAG_NONE,8,ray);
            while (q.Proceed()) {}
            return q.CommittedStatus()==COMMITTED_TRIANGLE_HIT ? 17u : 1u;
        }
        // Only the overlay needs a second query in building shade. Count
        // overlapping blockers once for lighting, but still tag vehicle hits.
        if (staticHit && (sun.w!=2 || b.x==0)) return 1;
    }
    if (sun.w!=2 || a.w<3 || (b.y>0 && b.x==0)) return staticHit ? 1u : 0u;
    ray.TMin = max(.025,ray.TMin);
    q.TraceRayInline(vehicleScene,RAY_FLAG_NONE,16,ray);
    while (q.Proceed()) {}
    if (q.CommittedStatus()==COMMITTED_TRIANGLE_HIT) {
        // F23 keeps the F20 marker but counts only non-vehicle occlusion.
        uint shadow = (staticHit || b.y==0) ? 1u : 0u;
        return shadow | (b.x>0 ? 16u : 0u);
    }
    return staticHit ? 1u : 0u;
}

void highlightVehicle(inout float4 value, float fraction) {
    // The deferred pass multiplies probe RGB by albedo. Use bright indirect
    // light for visibility on asphalt; leave the actual sun factor untouched.
    if (fraction>0)
        value.rgb = lerp(value.rgb,b.x==2 ? float3(0,6,8) :
                         b.x==3 ? float3(8,2,0) : float3(8,0,6),sqrt(saturate(fraction)));
}

// Opposite pairs keep the disc centred. Rotate a fixed pattern per pixel
// rather than per frame, so a stationary camera doesn't need temporal history.
float sunCoverage(RayDesc ray, uint2 pixel, float radius, bool traceStatic) {
    float3 light = ray.Direction;
    float3 axis = abs(light.z)<.99 ? float3(0,0,1) : float3(1,0,0);
    float3 u = normalize(cross(axis,light));
    float3 v = cross(light,u);
    float angle = 3.14159265 * frac(52.9829189 * frac(dot(float2(pixel),float2(.06711056,.00583715))));
    float s,c;
    sincos(angle,s,c);
    float3 x = radius*(c*u+s*v), y = radius*(c*v-s*u);
    // Vary the radius within each equal-area annulus. Fixed rings leave
    // visible steps even after the per-pixel rotation is filtered.
    const float2 axes[4] = {float2(1,0),float2(.707107,.707107),
                            float2(0,1),float2(-.707107,.707107)};
    float phase = frac(dot(float2(pixel),float2(.75487767,.56984029)));
    uint hits = 0;
    [loop] for (uint i=0;i<4;++i) {
        float r = sqrt((i+frac(phase+i*.618034))*.25);
        float3 offset = r*(axes[i].x*x+axes[i].y*y);
        ray.Direction = normalize(light+offset);
        hits += blocker(ray,traceStatic);
        ray.Direction = normalize(light-offset);
        hits += blocker(ray,traceStatic);
    }
    return hits * .125;
}

#define SUN_ROOT "SRV(t0),DescriptorTable(UAV(u0),SRV(t1,numDescriptors=3),UAV(u1)),RootConstants(num32BitConstants=20,b0),UAV(u2),SRV(t4),DescriptorTable(SRV(t5))"

[RootSignature(SUN_ROOT)]
[numthreads(64,1,1)]
void buildVehicles(uint3 id : SV_DispatchThreadID) {
    uint first = id.x*3;
    if (first >= uint(a.w)) return;
    uint stride,h;
    vehicleData.GetDimensions(stride,h);
    stride /= 4;
    // Full BLAS rebuild: NaN X marks a primitive inactive. Keep all indices
    // stable and never discard a partially matching or merely nearby triangle.
    if (vehicleData[uint2(4*(first%stride)+3,first/stride)] == -1) {
        [unroll] for (uint corner=0;corner<3;corner++)
            vehicleVertices.Store3((first+corner)*12,uint3(0x7fc00000u,0,0));
        return;
    }
    float3 v[3];
    bool valid = abs(viewData[int2(17,0)])==1;
    [unroll] for (uint i=0;i<3;++i) {
        uint index = first+i;
        int2 p = int2(4*(index%stride),index/stride);
        float4 pos = float4(vehicleData[p],vehicleData[p+int2(1,0)],
                            vehicleData[p+int2(2,0)],vehicleData[p+int2(3,0)]);
        // Undo the three squarings in the game's facetted atlas VS.
        v[i] = float3(pos.xy,(sqrt(sqrt(sqrt(pos.z)))-1)*1024);
        valid = valid && pos.w==1 && pos.z>0 && all(abs(v[i])<16384);
    }
    valid = valid && length(v[0]-v[1])<20 && length(v[0]-v[2])<20 && length(v[1]-v[2])<20;
    // Reject entire triangles, never individual corners.
    [unroll] for (uint j=0;j<3;++j)
        vehicleVertices.Store3((first+j)*12,asuint(valid ? v[j] : float3(0,0,0)));
}

[RootSignature(SUN_ROOT)]
[numthreads(8,8,1)]
void main(uint3 pixel : SV_DispatchThreadID) {
    uint2 size;
    target.GetDimensions(size.x, size.y);
    if (any(pixel.xy >= size)) return;
    uint2 p = pixel.xy;
    float4 value = colour.Load(int3(p,0));
    float z = depth.Load(int3(p,0));
    float2 xy = (float2(p)+.5)/size*float2(2,-2)+float2(-1,1);
    bool native = sun.w == 2;
    bool spatial = native && a.y > 0;
    // Invalid receivers (including panes) must neither receive nor contribute
    // visibility. Clear every pixel each dispatch, including early exits.
    if (spatial) coverage[p] = float4(0,0,0,-1);
    float slope = native ? viewData[int2(17,0)] : 0;
    if (native && abs(slope) != 1) {
        if (!spatial) target[p] = value;
        return;
    }
    float3 origin = native ? triple(0) : a.xyz;
    float3 axisX = native ? triple(3) : float3(a.w,b.xy);
    float3 axisY = native ? triple(6) : float3(b.zw,c.x);
    float3 dir = axisX*xy.x + axisY*xy.y + (native ? triple(9) : c.yzw);
    float4 projection = native ? float4(0,0,0,viewData[int2(16,0)]) : debugProjection;
    float t = projection.w/(z-(native ? viewData[int2(15,0)] : dot(projection.xyz,dir)));
    // Vehicle atlas draws were redirected regardless of camera depth.
    // Beyond the static pack's cutoff only trace those dynamic casters.
    bool traceStatic = t<=150;
    if (z>0 && z<1 && t>=.1 && (traceStatic || (native && a.w>=3))) {
        float3 receiver = origin + t*dir;
        [branch] if (native && a.x > 0) {
            if (windowReceiver(receiver,dir)) {
                if (!spatial) target[p] = value;
                return;
            }
        }
        RayDesc ray;
        ray.Direction = normalize(native ? triple(12) : sun.xyz);
        float3 n = receiverNormal(p,size,z,t,dir,axisX,axisY,projection);
        // Offset toward the visible side, even on backlit faces. A short
        // minimum lets those faces block the ray instead of leaking light.
        float cosine = dot(n,ray.Direction);
        float grazing = 1-saturate(abs(cosine));
        // Upward-facing pavement is already stable except near the horizon.
        // Taper the lift there to avoid shifting tight contacts at the curb.
        float bias = (.008 + .012*grazing*grazing)*saturate(1-n.z + grazing*grazing);
        ray.Origin = (traceStatic ? matchFacade(receiver,n) : receiver) + bias*n;
        // Keep the original minimum only where a silhouette gave no normal.
        ray.TMin = dot(n,n)>0 ? .004 : .03;
        ray.TMax = 400;
        // The probe already contains all remaining native casters.
        if (native) {
            float dark = slope > 0 ? 0 : 1;
            [branch] if (spatial) {
                // Keep the native shadow term separate until after filtering.
                coverage[p] = float4(n,sunCoverage(ray,p,a.y,traceStatic));
            } else {
                uint hit = blocker(ray,traceStatic);
                if (b.z>0) value.a = 1-dark;
                if (hit & 1u) value.a = dark;
                if (hit>1) highlightVehicle(value,1);
            }
        } else {
            bool blocked = blocker(ray,true)!=0;
            if (sun.w>0)
                value.rgb = blocked ? float3(.06,.20,.36) : float3(.95,.72,.28);
            else if (blocked)
                value.rgb *= .55;
        }
    }
    if (!spatial) target[p] = value;
}

// Each 8x8 group shares a two-pixel halo. No previous-frame history.
groupshared float4 tile[144];
groupshared float sceneZ[144];

[RootSignature(SUN_ROOT)]
[numthreads(8,8,1)]
void filterSun(uint3 pixel : SV_DispatchThreadID, uint3 local : SV_GroupThreadID,
               uint lane : SV_GroupIndex) {
    uint2 size;
    target.GetDimensions(size.x,size.y);
    int2 base = int2(pixel.xy)-int2(local.xy)-2;
    for (uint i=lane;i<144;i+=64) {
        int2 q = base+int2(i%12,i/12);
        bool inside = all(q>=0) && all(q<int2(size));
        int2 tap = clamp(q,0,int2(size)-1);
        float4 sampleData = inside ? coverage[tap] : float4(0,0,0,-1);
        // Packed coverage = all hits / 8 + 2 * vehicle hits. Decode before
        // any spatial comparisons so the visualization cannot change alpha.
        if (b.x>0 && sampleData.w>=2)
            sampleData.w -= 2*floor(sampleData.w*.5);
        tile[i] = sampleData;
        sceneZ[i] = depth.Load(int3(tap,0));
    }
    GroupMemoryBarrierWithGroupSync();
    uint2 p = pixel.xy;
    if (any(p>=size)) return;
    float4 value = colour.Load(int3(p,0));
    int centre = int(local.y+2)*12+int(local.x+2);
    float4 sample0 = tile[centre];
    if (sample0.w < 0) { target[p] = value; return; }
    if (b.x>0) highlightVehicle(value,floor(coverage[p].w*.5)*.125);
    float sum = sample0.w, weight = 1;
    // Endpoints far from a penumbra need no work. Never smear a binary
    // contact edge into the opposite endpoint.
    bool mixed = sample0.w>0 && sample0.w<1;
    [unroll] for (int j=0;j<4;++j) {
        int offset = j==0 ? -1 : j==1 ? 1 : j==2 ? -12 : 12;
        float neighbour = tile[centre+offset].w;
        mixed = mixed || (neighbour>0 && neighbour<1);
    }
    [branch] if (mixed && a.z==0 && dot(sample0.xyz,sample0.xyz)>.5) {
        float3 dx = triple(3)*(2.0/size.x);
        float3 dy = triple(6)*(-2.0/size.y);
        float3 dir = triple(9)+dx*(p.x+.5-size.x*.5)+dy*(p.y+.5-size.y*.5);
        float z = sceneZ[centre];
        float invZ = z-viewData[int2(15,0)];
        float3 n = sample0.xyz;
        // On the same plane: dot(n,deltaDir) == dot(n,dir)*deltaZ/invZ.
        // This keeps sloping roads smooth but rejects depth discontinuities.
        float scale = dot(n,dir)/invZ;
        float tolerance = max(length(dx),length(dy))*.75;
        // Use more of the tile on broad gradients. Tighten the kernel at
        // sharp transitions to keep nearby contact shadows well defined.
        float gradient = max(abs(tile[centre-1].w-tile[centre+1].w),
                             abs(tile[centre-12].w-tile[centre+12].w));
        float falloff = lerp(.18,.40,smoothstep(.5,1,gradient));
        [unroll] for (int y=-2;y<=2;++y) {
            [unroll] for (int x=-2;x<=2;++x) {
                if (!x && !y) continue;
                int k = centre+y*12+x;
                float4 tap = tile[k];
                float gap = abs(dot(n,dx*x+dy*y)-scale*(sceneZ[k]-z));
                float w = exp2(-falloff*(x*x+y*y));
                w *= smoothstep(.85,.97,dot(n,tap.xyz));
                w *= 1-smoothstep(.25,1,gap/tolerance);
                w *= 1-smoothstep(.5,.875,abs(sample0.w-tap.w));
                if (tap.w>=0) { sum+=tap.w*w; weight+=w; }
            }
        }
    }
    float dark = viewData[int2(17,0)]>0 ? 0 : 1;
    value.a = lerp(b.z>0 ? 1-dark : value.a,dark,saturate(sum/weight));
    target[p] = value;
}
