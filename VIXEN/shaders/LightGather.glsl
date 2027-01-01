// Light walks. Each starts at a camera hit and follows one direction until it
// reaches the sky or a surface whose stored light is already settled. Every
// surface on the way stores what arrived there. A camera hit is no special
// case, so the store also covers what the camera cannot see.
uint scramble(uint x) { return stir(x); }
float draw(inout uint seed) {
    seed=seed*1664525u+1013904223u;
    return float(scramble(seed)>>8u)*(1./16777216.);
}
vec3 cosineDirection(vec3 n,vec2 xi) {
    vec3 t=normalize(cross(abs(n.y)<.9 ? vec3(0,1,0) : vec3(1,0,0),n));
    float phi=6.28318530718*xi.x,u=xi.y;
    return sqrt(u)*(cos(phi)*t+sin(phi)*cross(n,t))+sqrt(1.-u)*n;
}
// Each invocation owns two scalar words, never a whole shared vector.
void writePair(uint i,uvec2 value) {
    uint j=i/4u,k=2u*(i&1u);
    if ((i&2u)==0u) {
        nodes[j].flux[k]=value.x;
        nodes[j].flux[k+1u]=value.y;
    } else {
        nodes[j].history[k]=value.x;
        nodes[j].history[k+1u]=value.y;
    }
}
#include "BodySun.glsl"
#include "ReceiverSky.glsl"
#include "LightNodeStore.glsl"
#include "SourceSample.glsl"
#include "Generated/MaterialRays.glsl"
#include "Generated/MaterialDefaults.glsl"

const uint walkSurfaces=4u;  // surfaces that store light, camera hit included
const uint walkSegments=8u;  // includes mirrors and glass
const float settledRays=16.; // a stored answer this old ends the walk

struct Surface { uint part; vec3 p,n,albedo,direct; float width; uint changed; };

// The directly visible sources at one surface. One is drawn in proportion to
// what it would give without a blocker. The sun alone costs one ray.
vec3 directArrival(uint part,vec3 p,vec3 n,uint tick,inout uint seed,inout uint changed) {
    float total=0.,chosen=0.,limit=0.;
    vec3 light=vec3(0.),dir=vec3(0.),place=vec3(0.);
    bool point=false;
    for (uint i=1u;i<directEnd();++i) {
        Light l=directLight(i);
        if (l.kind==2u || all(equal(l.radiance,vec3(0.)))) continue;
        float reach,attenuation;
        vec3 wi=lightDirectionAt(l,p,reach);
        vec3 arriving=lightArriving(l,reach,attenuation);
        arriving*=attenuation*max(0.,dot(n,wi));
        float w=dot(arriving,luminanceWeights);
        if (!(w>0.)) continue;
        total+=w;
        if (draw(seed)*total>=w) continue;
        chosen=w;
        light=arriving;
        dir=wi;
        place=l.direction_or_position;
        point=l.kind==1u;
        limit=point ? min(reach,shadowConfig.maxShadowDistance) : shadowConfig.maxShadowDistance;
    }
    if (chosen<=0.) return vec3(0.);
    vec3 start=p+n*surfaceClearance(part,shadowConfig.biasEpsilon,n,dir,0.);
    changed=max(changed,changeOn(start,dir,limit,tick));
    if (shadowConfig.enabled!=0u && brickShadow(start,dir,0.,limit,point,place,0.)) return vec3(0.);
    return light*(total/(chosen*3.14159265));
}

void walkLight(uint index,uint count) {
    uint tick=brickWord(brickHeader()-1u);
    if (index==0u && count!=0u) turnSources(tick);
    uvec2 size=lightExtent(),cells=(size+7u)/8u;
    uint total=cells.x*cells.y*walksPerCell;
    bool observe=observeWalks();
    uint end=uint(nodes.length())*4u-1u;
    uint row=end-3u*total+3u*index;
    if (observe && index==0u) writePair(end,uvec2(total,count));
    if (observe && index<total) writePair(row,uvec2(0u));
    if (index>=min(count,total)) return;
    // Unique launch lane before rotation. Only this retired slot's
    // feedback tail is writable, never the shared recipe or tree.
    uint scoutBase=terminalBase()+brickWord(brickHeader()+15u);
    bool scout=index<brickWord(scoutBase);
    uint scoutWord=scoutBase+1u+index;
    // Keep a contiguous rotating block for locality. Stratify launch_share
    // across the rest of the view without changing the funded walk count.
    if (count<total) {
        float share=uintBitsToFloat(brickWord(brickHeader()-17u));
        uint spread=clamp(uint(round(share*float(count))),1u,count);
        uint block=count-spread;
        if (index>=block)
            index=block+uint(float(index-block)*(float(total-block)/float(spread)));
        index=(index+(tick*count)%total)%total;
    }
    uint cell=index/walksPerCell,j=index%walksPerCell;
    uint key=scramble(cell^scramble(tick));
    uvec2 pixel=8u*uvec2(cell%cells.x,cell/cells.x)+4u*uvec2(j&1u,j>>1u)
               +(uvec2(key>>(4u*j),key>>(4u*j+2u))&3u);
    pixel=min(pixel,size-1u);
    uint slot=pixel.y*size.x+pixel.x;
    uint part=hitRecords[slot]._pad1[0];
    if (PAYLOAD_INSTANCE_INDEX(hitRecords[slot])==0xffffffffu || part==0xffffffffu) return;
    uint seed=scramble(index^scramble(tick^0x4546u));
    float rows=float(size.y),pixelSize=PayloadPrimaryFootprint(hitRecords[slot]);
    float footprint=pixelSize;
    Surface at[walkSurfaces];
    vec3 p=PAYLOAD_POSITION(hitRecords[slot]),n=PAYLOAD_NORMAL(hitRecords[slot]);
    at[0]=Surface(part,p,n,vec3(0.),vec3(0.),pixelWidth(p,rows),0u);
    uint surfaces=1u;
    // Spread each cell's directions over time.
    uvec2 phase=uvec2(scramble(index),scramble(index^0x9e3779b9u))+tick*uvec2(0xc13fa9a9u,0x91e10da5u);
    vec3 dir=cosineDirection(n,vec2(phase>>8u)*(1./16777216.));
    vec3 through=vec3(1.),tail=vec3(0.);
    // Track contributions at the first surface, before history filtering.
    vec3 sky=vec3(0.),directBounce=vec3(0.),history=vec3(0.),lamp=vec3(0.);
    uint tailChanged=0u;
    bool inside=false;
    Candidates all=Candidates(0u,brickWord(brickHeader()-7u),0xffffffffu,0.,0.,0u);
    for (uint segment=0u;segment<walkSegments;++segment) {
        p+=inside ? -n*(.0004*instanceMinimumAxisScale(brickWord(partAddress(part)+7u)))
                  : n*surfaceClearance(part,0.,n,dir,footprint);
        footprint=0.;
        g_startsInside=inside;
        uint owner;
        vec2 bracket;
        bool struck=traceCandidates(all,p,dir,vec2(0.,1e30),false,false,vec3(0.),0.,owner,bracket);
        g_startsInside=false;
        at[surfaces-1u].changed=max(at[surfaces-1u].changed,changeOn(p,dir,struck ? bracket.x : 1e30,tick));
        if (!struck) {
            tail=through*skySource()*skyGradient(dir.y);
            if (observe) sky=tail;
            break;
        }
        part=targetPart;
        if (scout && part<brickWord(brickHeader()+15u) &&
            summaryAddress(treeTerminal(part))==noSummary) {
            occupancyGrid[scoutWord]=float(part+1u);
            scout=false;
        }
        p+=dir*bracket.x;
        uint a=partAddress(part),material;
        float emission,roughness;
        // Resolve both geometry and tint from the selected part. On Dozen
        // the separate owner output can disagree after the traversal loop.
        uint hitBody=brickWord(a+7u);
        vec3 albedo=clamp(resolveField(a,hitBody,VisibilityRoot(0.,0.,0u,1u),p,dir,true,n,material,emission,roughness),0.,1.);
        if (targetSummary!=noSummary) albedo=clamp(summaryColour(targetSummary),0.,1.);
        if (dot(n,n)<=1e-16) n=-dir;
        float facing=dot(n,-dir);
        if (facing<=0.) break;
        float metal=defaultMetallic;
        if (brickWord(a+10u)!=4u) roughness=defaultRoughness;
        if (material!=0u && material<uint(materials.length())) {
            metal=materials[material].metalness;
            roughness=materials[material].roughness;
        }
        SurfaceLobes lobes=DeclareRays(metal*(1.-roughness),defaultTransmission,defaultIor,defaultAbsorption);
        if (lobes.valid==0u) break;
        vec3 next=cosineDirection(n,vec2(draw(seed),draw(seed)));
        float choice=lobes.mirror+lobes.sheet>0. ? draw(seed) : 0.;
        MaterialRayRequest ray=RequestRay(lobes,clamp(facing,0.,1.),choice,clamp(dot(n,next),1e-8,1.));
        through*=albedo*ray.weight;
        inside=IsSheetRay(ray);
        if (inside) continue;
        if (IsMirrorRay(ray)) { dir=reflect(dir,n); continue; }
        // Emission is left to the lamp draw. A hit would count it twice.
        uint changed=0u;
        vec3 direct=directArrival(part,p,n,tick,seed,changed);
        float width=pixelWidth(p,rows),rays;
        vec3 stored=readNode(part,p,n,width,rays);
        if (rays>=settledRays || surfaces>=min(walkSurfaces,brickWord(brickHeader()-15u))) {
            tail=through*(direct+stored);
            if (observe) { directBounce=through*direct; history=through*stored; }
            tailChanged=changed;
            break;
        }
        at[surfaces++]=Surface(part,p,n,through,direct,width,changed);
        through=vec3(1.);
        dir=next;
    }
    // Hand the light back along the walk. A box that moved across any part of
    // it makes the older samples of all earlier surfaces doubtful.
    uint keepSources=keepAfterSources(tick);
    for (uint i=surfaces;i-->0u;) {
        Surface s=at[i];
        vec3 source=sampleSource(s.part,s.p,s.n,i==0u ? pixelSize : 0.,scramble(seed+i));
        vec3 light=tail+source;
        if (observe) {
            lamp+=source;
            if (i!=0u) {
                sky*=s.albedo;
                directBounce=s.albedo*(s.direct+directBounce);
                history*=s.albedo;
                lamp*=s.albedo;
            }
        }
        tailChanged=max(tailChanged,s.changed);
        uint changed=tailChanged,keep=nodeKeep;
        if (keepSources!=0xffffffffu) {
            keep=tailChanged!=0u ? min(keep,keepSources) : keepSources;
            changed=tick;
        }
        depositNodes(s.part,s.p,s.n,s.width,light,keep,changed,tick,scramble(seed^(i*0x9e3779b9u)));
        tail=s.albedo*(s.direct+light);
    }
    if (observe) {
        const vec3 y=vec3(.2126,.7152,.0722);
        writePair(row,uvec2(1u,surfaces));
        writePair(row+1u,floatBitsToUint(vec2(dot(sky,y),dot(directBounce,y))));
        writePair(row+2u,floatBitsToUint(vec2(dot(history,y),dot(lamp,y))));
    }
}

// One lookup per 4x4 pixels. The shading pass shares it between pixels.
void storeSpot(uint index) {
    uvec2 size=lightExtent(),grid=spotGrid(size);
    if (index>=grid.x*grid.y) return;
    uvec2 q=spotPixel(uvec2(index%grid.x,index/grid.x),size);
    uint slot=q.y*size.x+q.x;
    uint slotIndex=4u*historyCount()+index;
    writePair(slotIndex,uvec2(0u));
    uint part=hitRecords[slot]._pad1[0];
    if (PAYLOAD_INSTANCE_INDEX(hitRecords[slot])==0xffffffffu || part==0xffffffffu) return;
    vec3 p=PAYLOAD_POSITION(hitRecords[slot]);
    float rays;
    vec3 light=readNode(part,p,PAYLOAD_NORMAL(hitRecords[slot]),pixelWidth(p,float(size.y)),rays);
    if (rays>0.) writePair(slotIndex,uvec2(packHalf2x16(light.rg),packHalf2x16(vec2(light.b,min(rays,65504.)))));
}
