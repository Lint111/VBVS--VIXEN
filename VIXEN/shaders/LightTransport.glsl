// Analytic and continuation passes share a pipeline and walker.
// Only immutable primary channels may be read here. Another lane can be
// writing flags and visibility for the same receiver.
uint scramble(uint x) {
    x ^= x>>16u; x*=0x7feb352du; x^=x>>15u; x*=0x846ca68bu;
    return x^(x>>16u);
}
float draw(inout uint seed) {
    seed = seed*1664525u+1013904223u;
    return float(scramble(seed)>>8u)*(1./16777216.);
}
vec3 cosineDirection(vec3 n,vec2 xi) {
    vec3 t=normalize(cross(abs(n.y)<.9 ? vec3(0,1,0) : vec3(1,0,0),n));
    float phi=6.28318530718*xi.x, u=xi.y;
    return sqrt(u)*(cos(phi)*t+sin(phi)*cross(n,t))+sqrt(1.-u)*n;
}

vec3 hemisphere(vec3 n,inout uint seed) {
    float u=draw(seed);
    return cosineDirection(n,vec2(u,draw(seed)));
}

uvec2 transportExtent() {
    return uvec2(occupancyGrid[brickHeader()-5u],occupancyGrid[brickHeader()-4u]);
}

// The first solar intersection is direct-owned. Parameterize launches by
// transverse area. Each guide conditions a COMPLETE mixture on one camera
// hit. Density includes both branches anywhere their supports overlap.
vec3 solarLaunch(vec3 sun, uint pilot, float globalShare, inout uint seed, out float density) {
    uint h=brickHeader();
    vec3 u=brickVector(h+4u), v=brickVector(h+8u);
    vec2 bias=vec2(occupancyGrid[h+7u],occupancyGrid[h+11u]);
    vec2 scale=vec2(length(u),length(v));
    vec2 lo=vec2(0.),hi=vec2(256.);
    if (PAYLOAD_INSTANCE_INDEX(hitRecords[pilot])!=0xffffffffu) {
        vec3 p=PAYLOAD_POSITION(hitRecords[pilot]);
        vec2 center=vec2(dot(p,u),dot(p,v))+bias;
        lo=max(lo,center-4.*scale);
        hi=min(hi,center+4.*scale);
        if (any(lessThanEqual(hi,lo))) { lo=vec2(0.); hi=vec2(256.); }
    }
    bool guided=draw(seed)>=globalShare;
    float s=draw(seed);
    vec2 jitter=vec2(s,draw(seed));
    vec2 pos=guided ? mix(lo,hi,jitter) : 256.*jitter;
    bool inside=all(greaterThanEqual(pos,lo)) && all(lessThan(pos,hi));
    density=scale.x*scale.y*(globalShare/65536.+
        (inside ? (1.-globalShare)/((hi.x-lo.x)*(hi.y-lo.y)) : 0.));
    vec2 offset=(pos-bias)/(scale*scale);
    return u*offset.x+v*offset.y+sun*occupancyGrid[h-6u];
}

// Projection is a measurement only. Never use it for transport admission.
uint visibilityClass(vec3 p,uint owner) {
    vec3 delta=p-pc.cameraPos;
    float z=dot(delta,pc.cameraDir);
    if (z<=0.) return 1u;
    vec2 xy=vec2(dot(delta,pc.cameraRight)/pc.aspect,-dot(delta,pc.cameraUp));
    vec2 uv=.5+.5*xy/(z*tan(radians(pc.fov*.5)));
    if (any(lessThan(uv,vec2(0.))) || any(greaterThanEqual(uv,vec2(1.)))) return 1u;
    uvec2 size=transportExtent();
    uvec2 pixel=min(uvec2(uv*vec2(size)),size-1u);
    uint slot=pixel.x+pixel.y*size.x;
    float width=max(.0005,z*2.*tan(radians(pc.fov*.5))/float(size.y));
    return PAYLOAD_INSTANCE_INDEX(hitRecords[slot])!=owner ||
        distance(p,PAYLOAD_POSITION(hitRecords[slot]))>5.*width ? 2u : 0u;
}

#include "WorldDeposit.glsl"
#include "BodySun.glsl"
#include "SourceSample.glsl"
#include "TransportBudget.glsl"
#include "ReceiverSky.glsl"

// Reserve one ticket per optional wave and cohort before splitting
// discretionary segments between sky visibility and photon continuation.
uvec2 receiverBudget(uint count) {
    uint h=brickHeader();
    uint minimum=(count/64u)*(brickWord(h-15u)-brickWord(h-16u));
    uint available=brickWord(h-17u)-minimum;
    uvec2 blocks=(transportExtent()+7u)/8u;
    uint cells=blocks.x*blocks.y;
    uint rays=min(2u*cells,available-available/4u);
    uint finite=min(cells,rays-rays/4u);
    return uvec2(finite,rays-finite);
}

// Escaping *emitter* paths have no camera receiver. Sample the other
// direction from actual primary hits, including off-screen blockers.
void sampleReceiver(uint index,uint rays,bool localSource) {
    uvec2 size=transportExtent(), grid=(size+7u)/8u;
    uint tick=brickWord(brickHeader()-1u);
    // Stratify the prefix over the whole screen. Rotate strata every
    // frame, without overlapping writers even on partial edge tiles.
    uint row=index%grid.y;
    uint y=(row+scramble(tick)%grid.y)%grid.y;
    uint columns=1u+(rays-1u-row)/grid.y;
    uint x=((index/grid.y)*grid.x/columns+scramble(y^scramble(tick))%grid.x)%grid.x;
    uint cell=y*grid.x+x;
    uvec2 center=min(8u*uvec2(x,y)+4u,size-1u);
    uint slot=center.y*size.x+center.x;
    uint owner=PAYLOAD_INSTANCE_INDEX(hitRecords[slot]);
    if (owner==0xffffffffu) return;
    vec3 normal=PAYLOAD_NORMAL(hitRecords[slot]);
    if (localSource) {
        sampleSource(hitRecords[slot]._pad1[0],PAYLOAD_POSITION(hitRecords[slot]),normal,
            PayloadPrimaryFootprint(hitRecords[slot]),
            float(rays)/float(grid.x*grid.y),scramble(tick^scramble(slot)));
        return;
    }
    // Per-cell randomized R2 sequence. Unsigned wrap keeps the phase
    // well resolved on long runs, even after floating ticks lose precision.
    uvec2 phase=uvec2(scramble(cell),scramble(cell^0x9e3779b9u));
    phase+=tick*uvec2(0xc13fa9a9u,0x91e10da5u);
    vec3 dir=cosineDirection(normal,vec2(phase>>8u)*(1./16777216.));
    vec3 origin=PAYLOAD_POSITION(hitRecords[slot])+normal*surfaceClearance(hitRecords[slot]._pad1[0],0.,normal,dir,
        PayloadPrimaryFootprint(hitRecords[slot]));
    Candidates resident=Candidates(0u,brickWord(brickHeader()-7u),0xffffffffu,0.,0.,0u);
    uint blocker;
    vec2 interval;
    bool blocked=traceCandidates(resident,origin,dir,vec2(0.,1e30),true,false,vec3(0.),0.,blocker,interval);
    if (blocked) requestTile(targetPart,OCCLUDER);
    uint result=blocked ? 0u : skyEscaped | (uint(round((dir.y+1.)*31.5))<<24u);
    hitRecords[slot].color._pad0[0]=(tick&tickMask)|skySampled|result;
}
#include "Generated/MaterialRays.glsl"

// The primary and the sparse continuation stream address the same
// published Part. Reduce to the lowest numbered path independently of
// GPU scheduling, then invoke the coarse material variant once.
void binPath(uint i) {
    uint id=paths[i].tile;
    if (id==0xffffffffu) return;
    atomicMax(tiles[id].leader,pathLimit-i);
    atomicAdd(tiles[id].hits,1u);
    requestTile(id,BOUNCE);
}
#include "Generated/TilePrograms.glsl"

// A change to the selected field at the same Part index is also an
// invalidation, even if only the projection LOD has changed.
uvec2 tileVersion(uint id) {
    uint h=brickHeader();
    if (id>=brickWord(h+15u)) return uvec2(0);
    uint a=partAddress(id);
    return uvec2(brickWord(h-3u)^scramble(brickWord(a+9u)),
                 brickWord(h-2u)^scramble(brickWord(a+7u)));
}

// Camera already paid for precise primary evaluation. Retain a full
// representative from that pass. Shape-only slots never load a material.
// A bounce-only tile runs the same field provider at coarse LOD once
// for the entire bin. Promote on first use, even after wave zero.
void compileTile(uint id,uint depth) {
    uint requested=tiles[id].request;
    uint a=partAddress(id), owner=brickWord(a+7u);
    if (depth==0u) {
        uint tick=brickWord(brickHeader()-1u);
        bool warm=tiles[id].role!=0u && retainTile(tick,tiles[id].last,
            tiles[id].version,tileVersion(id)) && loadShape(id)==a;
        // Refresh a quarter of the coarse representatives each tick.
        if (!warm || (tiles[id].compiled==BOUNCE && ((id+tick)&3u)==0u))
            tiles[id].compiled=0u;
    }
    if (requested==0u) return;
    uint head=tiles[id].leader;
    if (depth==0u && requested==OCCLUDER && tiles[id].compiled!=OCCLUDER) {
        emitOccluder(id,a);
        tiles[id].compiled=OCCLUDER;
    }
    if (depth==0u && requested==CAMERA) {
        FrameHitPayload hit=hitRecords[tiles[id].cameraSlot-1u];
        emitCamera(id,a,PAYLOAD_ROUGHNESS(hit),defaultMetallic,PAYLOAD_EMISSION(hit),
            bodyTint(bodyInstances[owner]),PAYLOAD_ALBEDO(hit),defaultTransmission,
            defaultAbsorption,defaultIor,PAYLOAD_POSITION(hit),PAYLOAD_NORMAL(hit),
            PayloadHitDistance(hit),owner,PAYLOAD_SHADOW_VISIBILITY(hit));
        tiles[id].compiled=CAMERA;
    }
    if (head==0u) return;
    if (requested==BOUNCE && tiles[id].compiled!=BOUNCE) {
        Path path=paths[pathLimit-head];
        vec3 unused;
        uint material;
        float emission,roughness;
        vec3 albedo=resolveField(a,owner,VisibilityRoot(0.,0.,0u,1u),
            path.p,path.dir,false,unused,material,emission,roughness);
        float metal=defaultMetallic;
        if (brickWord(a+10u)!=4u) roughness=defaultRoughness;
        if (material!=0u && material<uint(materials.length())) {
            metal=materials[material].metalness;
            roughness=materials[material].roughness;
        }
        emitBounce(id,a,roughness,metal,emission,bodyTint(bodyInstances[owner]),albedo,
            defaultTransmission,defaultAbsorption,defaultIor);
        tiles[id].compiled=BOUNCE;
        atomicAdd(tileStats[11],1u);
    }
    atomicAdd(tileStats[0],tiles[id].hits);
    atomicAdd(tileStats[1],1u);
    tiles[id].leader=0u;
    tiles[id].hits=0u;
}

// Use exactly the primary resolver at the interaction, including wind,
// signed overrides, displaced planets and the selected LOD.
vec3 surfaceNormal(uint id,vec3 p,vec3 incoming) {
    uint a=loadShape(id), owner=brickWord(a+7u);
    vec3 n;
    uint material;
    float emission,roughness;
    resolveField(a,owner,VisibilityRoot(0.,0.,0u,1u),p,incoming,true,n,material,emission,roughness);
    return dot(n,n)>1e-16 ? n : -incoming;
}

const bool omitHidden=false;
bool scatterPath(inout Path path,uint depth,uint last) {
    uint id=path.tile;
    if (id==0xffffffffu) return false;
    uint owner=brickWord(partAddress(id)+7u);
    vec3 n=surfaceNormal(id,path.p,path.dir);
    if (dot(n,-path.dir)<=0.) return false;
    path.reached=depth+1u;
    SurfaceLobes lobes=DeclareRays(loadMetallic(id)*(1.-loadRoughness(id)),
        loadTransmission(id),loadIor(id),loadAbsorption(id));
    if (lobes.valid==0u) return false;
    uint hidden=visibilityClass(path.p,owner);
    if (hidden!=0u) atomicAdd(tileStats[1u+hidden],1u);
    if (depth>0u) {
        if (hidden==0u && path.prior!=0u) atomicAdd(tileStats[4],1u);
        if (!omitHidden || path.prior==0u)
            depositWorld(id,path.p,n,path.flux*(1.-lobes.mirror-lobes.sheet));
    }
    if (depth==last) return false;
    path.prior|=hidden;
    vec3 diffuse=hemisphere(n,path.seed);
    float choice=lobes.mirror+lobes.sheet>0. ? draw(path.seed) : 0.;
    MaterialRayRequest ray=RequestRay(lobes,clamp(dot(n,-path.dir),0.,1.),choice,
        clamp(dot(n,diffuse),1e-8,1.));
    path.flux*=clamp(loadAlbedo(id),0.,1.)*ray.weight;
    bool transmitted=IsSheetRay(ray);
    path.dir=transmitted ? path.dir : (IsMirrorRay(ray) ? reflect(path.dir,n) : diffuse);
    path.p+=transmitted ? -n*(.0004*instanceMinimumAxisScale(owner)) :
        n*surfaceClearance(id,0.,n,path.dir,0.);
    g_startsInside=transmitted;
    return indirectRole(path.flux)!=0u;
}

void transportPath(uint index,uint count,uint depth) {
    uint h=brickHeader(),tick=brickWord(h-1u);
    uint floorDepth=brickWord(h-16u),maxDepth=brickWord(h-15u);
    uint cohort=index/64u;
    uvec2 size=transportExtent();
    uint side=uint(ceil(sqrt(float(hitRecords.length())/float(count))));
    while (((size.x+side-1u)/side)*((size.y+side-1u)/side)>count) side++;
    uint columns=(size.x+side-1u)/side;
    uvec2 cell=uvec2(index%columns,index/columns);
    Path path;
    bool live;
    Candidates list=Candidates(0u,brickWord(h-7u),0xffffffffu,0.,0.,0u);
    if (depth==0u) {
        vec3 axis=brickVector(h+12u);
        path.seed=scramble(index^scramble(tick));
        uint offset=uint(draw(path.seed)*float(side*side));
        uvec2 pixel=cell*side+uvec2(offset%side,offset/side);
        uint pilot=all(lessThan(pixel,size)) ? pixel.y*size.x+pixel.x : scramble(path.seed)%uint(hitRecords.length());
        float density;
        bool solar=dot(axis,axis)>0.;
        path.dir=solar ? -normalize(axis) : vec3(0.,-1.,0.);
        path.p=solarLaunch(-path.dir,pilot,occupancyGrid[h-14u],path.seed,density);
        list=lightCandidates(path.p,path.dir,axis,false);
        list.z=1e30; list.dz=0.;
        path.flux=solar ? bodySun().radiance/(density*float(count)) : vec3(0.);
        path.pilot=pilotScore(pilot,-path.dir);
        path.survival=0.;
        path.score=path.pilot;
        path.reached=0u;
        path.prior=0u;
        live=indirectRole(path.flux)!=0u;
        if (gl_LocalInvocationIndex==0u) {
            uvec2 rays=receiverBudget(count);
            uint spare=brickWord(h-17u)-rays.x-rays.y, groups=count/64u;
            quota[cohort]=spare/groups+uint(cohort<spare%groups);
        }
    } else {
        path=paths[index];
        live=scatterPath(path,depth-1u,maxDepth);
        if (depth>maxDepth) {
            if ((brickWord(h-9u)>>2u)!=0u && cell.y*side<size.y)
                hitRecords[cell.y*side*size.x+cell.x*side].color._pad0[0]=
                    packUnorm4x8(vec4(path.pilot,float(path.reached)/float(maxDepth+1u),path.survival,1.));
            return;
        }
        if (depth>floorDepth) {
            if (gl_LocalInvocationIndex==0u) remainingSlots=quota[cohort];
            barrier();
            float w=occupancyGrid[h-10u]+pow(path.score,float(depth-floorDepth));
            uint weight=live ? max(1u,uint(round(64.*w))) : 0u;
            float probability;
            uint phase=scramble(cohort^scramble(tick));
            float multiplier=scheduleWave(weight,maxDepth+1u-depth,scramble(phase+depth),probability);
            if (gl_LocalInvocationIndex==0u) quota[cohort]=remainingSlots;
            if (depth==floorDepth+1u) path.survival=probability;
            live=multiplier>0.;
            path.flux*=multiplier;
        }
    }
    path.tile=0xffffffffu;
    if (live) {
        uint owner;
        vec2 bracket;
        if (traceCandidates(list,path.p,path.dir,vec2(0.,1e30),false,false,
            vec3(0.),0.,owner,bracket)) {
            path.tile=targetPart;
            path.p+=path.dir*bracket.x;
            path.score=clamp(.5*path.pilot+.5*occupancyGrid[h-12u]/(1.+bracket.x)+
                occupancyGrid[h-11u]*max(path.flux.r,max(path.flux.g,path.flux.b)),0.,1.);
        }
    }
    paths[index]=path;
}

// Load and unload one role at a time. Unobserved indirects retain
// allocation four frames, but an edit invalidates them immediately.
void publishTile(uint id) {
    uint h=brickHeader(), tick=brickWord(h-1u);
    uint request=tiles[id].request, role=tiles[id].role;
    if (id==0u && gl_LocalInvocationIndex==0u) tileStats[5]=brickWord(h+15u);
    if (request==0u && role==0u) return;
    uvec2 version=tileVersion(id);
    bool valid=role!=0u && id<brickWord(h+15u) &&
        retainTile(tick,tiles[id].last,tiles[id].version,version);
    uint target=request!=0u ? request : (valid ? role : 0u);
    uint age=valid && role>=BOUNCE && target>=BOUNCE ? tiles[id].age : 0u;
    uint j=64u*id+gl_LocalInvocationIndex;
    if (max(target,role)>=BOUNCE) {
        uvec4 q=irradiance[j].flux;
        vec4 old=irradiance[j].history;
        vec3 power=vec3(q.xyz)/65536.;
        // Four empty observations regularize a cold lattice before it
        // reaches the exposure meter. Confidence follows the world tile,
        // independent of camera motion or per-pixel rejection.
        for (int c=0;c<3;c++)
            power[c]=historyMix(age==0u ? 0. : old[c],power[c],float(age)+4.);
        uint normal=q.w!=0u ? q.w : (age>0u ? floatBitsToUint(old.w) : 0u);
        irradiance[j].history=target>=BOUNCE ? vec4(power,uintBitsToFloat(normal)) : vec4(0.);
        irradiance[j].flux=uvec4(0);
    }
    // No other lane may still be loading this directory entry.
    barrier();
    if (gl_LocalInvocationIndex==0u) {
        if (role!=0u && (!valid || target==0u)) atomicAdd(tileStats[7],1u);
        if (target!=0u && (!valid || target!=role)) atomicAdd(tileStats[8],1u);
        tiles[id].role=target;
        tiles[id].version=version;
        tiles[id].age=target>=BOUNCE ? min(16u,age+1u) : 0u;
        if (request!=0u) tiles[id].last=tick;
        tiles[id].request=0u;
        tiles[id].cameraSlot=0u;
        if (target==0u) tiles[id].compiled=0u;
    }
}
