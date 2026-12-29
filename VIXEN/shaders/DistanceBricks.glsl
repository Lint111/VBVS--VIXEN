#ifndef VIXEN_DISTANCE_BRICKS
#define VIXEN_DISTANCE_BRICKS
#include "ForwardSlabs.glsl"

#include "PartDirectory.glsl"
#include "Plant.glsl"
#include "PlanetExit.glsl"

#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
// Worker specializes only these inputs of the actual primary module.
layout(constant_id=100) const uint fieldKinds=15u;
layout(constant_id=101) const uint fieldChunks=0xffffffffu;
layout(constant_id=102) const uint fieldEdits=1u;
#else
const uint fieldKinds=15u, fieldChunks=0xffffffffu, fieldEdits=1u;
#endif

// A single forward bracket in world metres. The plant inverse map is
// affine along a ray, so the directional scale stays constant through
// the entire march. Every ray sees the same phase and voxel overrides.
bool tracePart(uint a, vec3 origin, vec3 dir, vec2 range, float footprint, bool shadow, out vec2 bracket) {
    vec3 lo=brickVector(a)-origin, hi=brickVector(a+4u)-origin;
    vec2 t=forwardSlabs(lo,hi,dir);
    t.x=max(t.x,range.x);
    t.y=min(t.y,range.y);
    float scale=occupancyGrid[a+8u];
    if (t.x>t.y || scale<=0.) return false;
    uint owner=brickWord(a+7u),kind=brickWord(a+10u);
    vec3 local=origin-instanceTranslation(owner), velocity=dir;
    bool plant=(fieldKinds&6u)!=0u && (kind==1u || kind==2u);
    vec3 center=vec3(0),radius=vec3(1);
    if (plant) {
        local=organPos(a,toRest(a,origin));
        velocity=transpose(organBasis(a))*vec3(dir.x-wind(a)*dir.y,dir.yz)
                 /brickVector(a+20u)*vec3(.71,1.,.71);
        scale=1./length(velocity);
        // Both providers refer to the same smooth union certificate.
        // RecipeCalls expands each sphere by .0005, then k/4 + .0005.
        radius=vec3(.736,1.026,.736);
        if (occupancyGrid[a+19u]>=0.) {
            vec2 detail=forwardSlabs(-radius-local,radius-local,velocity);
            t.x=max(t.x,detail.x);
            t.y=min(t.y,detail.y);
            if (t.x>t.y) return false;
        }
    } else {
        local=instanceWorldToLocalPoint(owner,origin);
        velocity=instanceWorldToLocalVector(owner,dir);
        scale=1./length(velocity);
    }
    bool planet=(fieldKinds&8u)!=0u && kind==3u;
    vec3 shape;
    if (planet) shape=vec3(bodyInstances[owner].recipeParams[0],
        bodyInstances[owner].recipeParams[1],bodyInstances[owner].recipeParams[2]);
    uint level=0u;
    if (fieldEdits!=0u && plant && occupancyGrid[a+19u]!=0.) {
        float cone=max(0.,footprint)+max(0.,t.x)*VIXEN_QUERY_RAY_SIZE_COEF;
        float pitch=.04*occupancyGrid[a+23u];
        level=min(uint(findMSB(max(1u,uint(min(cone/pitch,64.)))))+uint(shadow),3u);
    }
    float span=t.y-t.x;
    // The planet error budget is an upper bound. A fixed half-metre
    // tolerance would classify the bounding box as a hit on a small sphere.
    float epsilon = planet ? min(.55,.0001*shape.x*scale) : .00015*scale;
    float floorStep=max(.00002*scale,planet ? .45*epsilon : span/512.);
    float dt=0.,last=0.,previous=0.;
    vec3 q0=local+t.x*velocity;
    for (int step=0;step<1024;++step) {
        vec3 q=q0+dt*velocity;
        float d;
        if (planet) {
            float lip=recipeLipschitzBound(bodyInstances[owner].recipeId,shape);
            float signedDistance=evalSdf(bodyInstances[owner].recipeId,q,vec3(0),shape);
            d=signedDistance*scale/lip;
            if(step==0 && escapesPlanet(signedDistance,epsilon*lip/scale,length(q),
                                       lip-1.,length(velocity),dot(q,velocity))) return false;
        } else {
#ifdef VIXEN_UBER_RECIPE_SPLICED
            d=evalTileChunk(brickWord(a+9u),q,bodyInstances[owner].recipeParams,fieldChunks)*scale;
#else
            return false;
#endif
            if (fieldEdits!=0u && plant) d=composeDelta(a,toRest(a,origin+dir*(t.x+dt)),d,level);
        }
        if (d<=epsilon) {
            if (d<0. && previous>0.) dt=mix(last,dt,previous/(previous-d));
            bracket=t.x+vec2(dt,last);
            return true;
        }
        last=dt;
        previous=d;
        dt+=max(floorStep,.98*d);
        if (dt>span) return false;
    }
    ++g_recipeTraceExhaustedRays;
    return false;
}
#endif
