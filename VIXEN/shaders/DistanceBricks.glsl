#ifndef VIXEN_DISTANCE_BRICKS
#define VIXEN_DISTANCE_BRICKS
#include "ForwardSlabs.glsl"
#include "ForwardSphere.glsl"

#include "PartDirectory.glsl"
#include "Plant.glsl"
#include "PlanetExit.glsl"
#include "StoredSdf.glsl"
#include "MipFallback.glsl"

#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
// Worker specializes only these inputs of the actual primary module.
layout(constant_id=100) const uint fieldKinds=63u;
layout(constant_id=101) const uint fieldChunks=0xffffffffu;
layout(constant_id=102) const uint fieldEdits=1u;
#else
const uint fieldKinds=63u, fieldChunks=0xffffffffu, fieldEdits=1u;
#endif

// A stored part uses the same bracket and world distance as a recipe.
// Skip an unallocated brick in one step. In an occupied binary brick, stop
// at the next voxel face. The displacement is in grid cells along the ray.
float gridExit(vec3 p, vec3 direction, float edge) {
    vec3 cell=floor(p/edge);
    vec3 face=(cell+step(vec3(0.),direction))*edge;
    vec3 advance=(face-p)/mix(direction,vec3(1.),equal(direction,vec3(0.)));
    advance=mix(advance,vec3(3.402823e38),equal(direction,vec3(0.)));
    return min(advance.x,min(advance.y,advance.z));
}

uint voxelNumber(uvec3 cell) {
    uvec3 v=cell & 7u;
    return v.x+8u*v.y+64u*v.z;
}

// The pools of a stored body are readable only after its complete upload.
bool storedResident() {
    return octreeConfig.brickResident!=0u &&
        (octreeConfig.formatId==FORMAT_BINARY || (octreeConfig._tailPad[0]&3u)==3u);
}

// The node tree and its mips stay resident while bricks stream. Return the leaf
// over a brick, or none and the power-of-two extent (in bricks) of the empty node.
const uint noMipNode=0xffffffffu;
uint storedMipNode(ivec3 brick, out int level) {
    uint parent=0u;
    for (level=findMSB(uint(octreeConfig.bricksPerAxis))-1; level>=0; --level) {
        uvec2 descriptor=esvoNodes[uint(octreeConfig.nodeArrayBase)+parent];
        uint valid=getValidMask(descriptor), leaves=getLeafMask(descriptor);
        ivec3 bit=(brick>>level)&1;
        int child=bit.x|(bit.y<<1)|(bit.z<<2);
        if ((valid&(1u<<child))==0u) return noMipNode;
        if ((leaves&(1u<<child))!=0u) return resolveLeafDescriptorIndex(descriptor,valid,leaves,child);
        parent=getChildPointer(descriptor)+uint(bitCount(valid & ~leaves & ((1u<<child)-1u)));
    }
    level=0;
    return parent;
}

float storedStep(vec3 p, vec3 direction, uint sdfBase, out uvec2 address) {
    address=uvec2(0xffffffffu);
    int side=octreeConfig.bricksPerAxis;
    vec3 cellPoint=clamp(p+direction*.0002,vec3(0.),vec3(float(side*8)-.0005));
    ivec3 cell=ivec3(cellPoint);
    if (!storedResident()) {
        int level;
        uint node=storedMipNode(cell/8,level);
        if (node==noMipNode || !mipHasCoverage(node))
            return gridExit(cellPoint,direction,float(8<<level))+.0002;
        address=uvec2(0u); // a mip has no source brick to pick
        return 0.;
    }
    uint grid=octreeConfig.brickLookupBase;
    uint slot=brickLookup[grid+_gridToLookupIdx(cell/8,side)];
    if (slot==0xffffffffu) return gridExit(cellPoint,direction,8.)+.0002;
    uint voxel=voxelNumber(uvec3(cell));
    uint source=uint(octreeConfig.brickArrayBase);
    if (octreeConfig.formatId==FORMAT_BINARY) {
        source+=slot;
        if (brickData[source*VX_VOXELS_PER_BRICK+voxel]==0u)
            return gridExit(cellPoint,direction,1.)+.0002;
        address=uvec2(source,voxel);
        return 0.;
    }
    float value=sampleSdfTrilinearAtBase(p,g_octreeIdx,sdfBase);
    // A missing stencil corner contributes the positive pool sentinel.
    if (value>100.) return 1.;
    // Integer grid locations are SDF sample centres. Attribute the hit
    // to the closest sample, including across compact brick boundaries.
    if (value<=.001) {
        ivec3 sampleCell=ivec3(clamp(p+.5,vec3(0.),vec3(side*8-1)));
        uint sampleSlot=brickLookup[grid+_gridToLookupIdx(sampleCell/8,side)];
        if (sampleSlot!=0xffffffffu) {
            slot=sampleSlot;
            voxel=voxelNumber(uvec3(sampleCell));
        }
    }
    address=uvec2(source+brickLookup[grid+uint(side*side*side)+slot],voxel);
    return value;
}

// Where a stored part was hit: the tree that holds the surface, the point and
// ray in its grid cells, and the node when a mip stands in for its bricks.
struct StoredHit { int octree; uint mip; vec3 grid; vec3 ray; };
StoredHit g_storedHit=StoredHit(-1,noMipNode,vec3(0.),vec3(0.));

// A leaf with its far bit set holds another tree. The table is empty in a
// scene without nested trees, so other scenes never walk nodes here.
const int maxTierHops=5;
bool nestedLeaf(vec3 cell, out uint node, out uint tier, out float edge) {
    int level;
    node=storedMipNode(ivec3(cell)/8,level);
    edge=float(8<<level);
    if (node==noMipNode) return false;
    uvec2 leaf=esvoNodes[uint(octreeConfig.nodeArrayBase)+node];
    tier=octreeConfig.tierRefTableBase+getTierRefIndex(leaf);
    return getFarBit(leaf) && tier<uint(tierRefTable.length());
}

// The channel pools must be complete before a stored tree can be marched.
bool storedSdfBase(out uint sdfBase) {
    sdfBase=0u;
    if (octreeConfig.bricksPerAxis<=0 || octreeConfig.brickSize!=8) return false;
    if (octreeConfig.formatId==FORMAT_BINARY) return true;
    if (octreeConfig.formatId!=FORMAT_STORED_SDF) return false;
    sdfBase=channelBaseFloats(SEM_SDF);
    return !storedResident() || sdfBase!=0xffffffffu;
}

vec3 tierOrigin(uint tier) {
    return vec3(tierRefTable[tier].childOriginLocal[0],tierRefTable[tier].childOriginLocal[1],
                tierRefTable[tier].childOriginLocal[2])-1.;
}

// Both trees are cubes related by an offset and a scale, so world distance
// along the ray is unchanged when the march moves into the child.
bool enterTier(uint tier, inout vec3 grid, inout vec3 ray, out uint sdfBase) {
    int parent=g_octreeIdx;
    float width=float(octreeConfig.bricksPerAxis*8);
    uint child=tierRefTable[tier].childOctreeIndex;
    sdfBase=0u;
    if (child>=uint(configs.length())) return false;
    g_octreeIdx=int(child);
    if (!storedResident() || !storedSdfBase(sdfBase)) {
        g_octreeIdx=parent;
        return false;
    }
    float zoom=float(octreeConfig.bricksPerAxis*8)/tierRefTable[tier].childScale;
    grid=(grid/width-tierOrigin(tier))*zoom+.5*float(octreeConfig.bricksPerAxis*8);
    ray*=zoom/width;
    return true;
}

// Set for a ray that passes through a sheet. It starts inside the solid
// and walks to the far wall before any surface can stop it.
bool g_startsInside=false;
uint g_partSteps=0u; // field evaluations of the last traced part

// Only the recipe census and the trace probe variants compile this record. A ray may
// march several parts of one body: its steps add up and its nearest surface stays.
#ifdef VIXEN_SDF_TRACE_PROBE
uint g_probeSteps=0u;
bool g_probeHit=false;
#endif
void recordRecipeMarch(uint recipe, vec3 origin, vec3 velocity, uint params, float world, float scale,
                       float distance, float advance, vec2 interval, uint term, bool shadow) {
#ifdef VIXEN_UBER_RECIPE_SPLICED
    if (recipe<2u || shadow) return;
#ifdef VIXEN_RECIPE_EVAL_COUNTERS
    if (term==1u) { recordRecipeHitSteps(g_partSteps); }
#endif
#ifdef VIXEN_SDF_TRACE_PROBE
    g_probeSteps+=g_partSteps;
    if (term==SDF_TRACE_TERM_HIT || !g_probeHit) {
        float t=world/scale;
        vec3 ray=velocity*scale, p=origin+ray*t;
        vec3 gradient=recipeFieldGradient(recipe,p,params);
        g_probeHit=term==SDF_TRACE_TERM_HIT;
        sdfTraceProbeRecord(ivec2(gl_GlobalInvocationID.xy),g_probeSteps,term,recipe,0u,t,distance/scale,p,
            gradient,0.,interval.x/scale,interval.y/scale,advance/scale);
    } else {
        sdfTraceProbeWords[(uint(gl_GlobalInvocationID.y)*uint(imageSize(outputImage).x)+
            uint(gl_GlobalInvocationID.x))*SDF_TRACE_PROBE_WORDS]=g_probeSteps;
    }
#endif
#endif
}

// The directional detail interval is independent of the current
// closest hit. Reject clear organ boxes before sorting secondary work.
bool clipOrgan(uint a, vec3 origin, vec3 dir, inout vec2 t, out vec3 local, out vec3 velocity) {
    local=organPos(a,toRest(a,origin));
    velocity=transpose(organBasis(a))*vec3(dir.x-wind(a)*dir.y,dir.yz)
             /brickVector(a+20u)*vec3(.71,1.,.71);
    // RecipeCalls expands each sphere by .0005, then k/4 + .0005.
    if (occupancyGrid[a+19u]>=0.) {
        vec3 radius=vec3(.736,1.026,.736);
        vec2 detail=forwardSlabs(-radius-local,radius-local,velocity);
        t.x=max(t.x,detail.x);
        t.y=min(t.y,detail.y);
    }
    return t.x<=t.y;
}

// A single forward bracket in world metres. The plant inverse map is
// affine along a ray, so the directional scale stays constant through
// the entire march. Every ray sees the same phase and voxel overrides.
vec2 partInterval(uint a,vec3 origin,vec3 dir) {
    // The unspecialized path admits both shapes. In a box-only
    // directory the primary compiler can remove the chord entirely.
    float outer=(fieldKinds&32u)!=0u ? occupancyGrid[a+3u] : 0.;
    return outer>0. ? forwardSphere(brickVector(a+12u)-origin,outer,dir)
                    : forwardSlabs(brickVector(a)-origin,brickVector(a+4u)-origin,dir);
}

bool tracePart(uint a, vec3 origin, vec3 dir, vec2 range, float footprint, bool shadow, out vec2 bracket, out uvec2 address) {
    address=uvec2(0u);
    g_partSteps=0u;
    vec2 t=partInterval(a,origin,dir);
    t.x=max(t.x,range.x);
    float whole=t.y-t.x;
    t.y=min(t.y,range.y);
    float scale=occupancyGrid[a+8u];
    if (t.x>t.y || scale<=0.) return false;
    uint owner=brickWord(a+7u),kind=brickWord(a+10u);
    vec3 local=origin-instanceTranslation(owner), velocity=dir;
    bool plant=(fieldKinds&6u)!=0u && (kind==1u || kind==2u);
    if (plant) {
        if (!clipOrgan(a,origin,dir,t,local,velocity)) return false;
        scale=1./length(velocity);
    } else {
        local=instanceWorldToLocalPoint(owner,origin);
        velocity=instanceWorldToLocalVector(owner,dir);
        scale=1./length(velocity);
    }
    bool stored=(fieldKinds&16u)!=0u && kind==4u;
    uint sdfBase=0u;
    if (stored) {
        uint index=brickWord(a+9u);
        if (index>=uint(configs.length())) return false;
        g_octreeIdx=int(index);
        if (!storedSdfBase(sdfBase)) return false;
        float width=float(octreeConfig.bricksPerAxis*8);
        local=(octreeConfig.worldToLocal*vec4(local,1.)).xyz*width;
        velocity=mat3(octreeConfig.worldToLocal)*velocity*width;
        scale=1./length(velocity);
        vec2 lattice=forwardSlabs(-local,vec3(width)-local,velocity);
        t=vec2(max(t.x,lattice.x),min(t.y,lattice.y));
        if (t.x>=t.y) return false;
    }
    bool planet=(fieldKinds&8u)!=0u && kind==3u;
    vec3 shape;
    if (planet) shape=sphereArguments(bodyInstances[owner].parameterStart);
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
    if (stored) {
        epsilon=octreeConfig.formatId==FORMAT_BINARY ? 0. : .001*scale;
        floorStep=.0001*scale;
    }
    float dt=0.,last=0.,previous=0.;
    vec3 q0=local+t.x*velocity;
    // A recipe is an exact distance: the floor step may not jump a chord that
    // two clear samples cannot exclude.
    bool exact=!stored && !planet && !plant;
    float clear=range.y-t.x;
    if (exact) {
        // Take the same steps whether or not a nearer hit ends the ray, so that
        // coincident surfaces tie exactly. Stop once the ray is clear that far.
        epsilon=.000005*scale;
        span=whole;
        floorStep=max(.00002*scale,whole/512.);
    }
    float coarse=floorStep, finest=.00001*scale, gap=3.402823e38, closest=0.;
    bool nested=stored && tierRefTable.length()>0;
    bool leaving=g_startsInside && t.x<=range.x;
    int hops=0;
    StoredHit parked=StoredHit(-1,noMipNode,vec3(0.),vec3(0.));
    float parkedT=0.;
    int limit=stored ? max(1024,octreeConfig.bricksPerAxis*48) : 1024;
    for (int step=0;step<limit;++step) {
        ++g_partSteps;
        vec3 q=q0+dt*velocity;
        float d, leafExit=3.402823e38;
        if (stored) {
            vec3 ray=velocity*scale;
            if (nested) {
                uint node,tier;
                float edge;
                vec3 cell=clamp(q+ray*.0002,vec3(0.),vec3(float(octreeConfig.bricksPerAxis*8)-.0005));
                bool crossing=nestedLeaf(cell,node,tier,edge);
                leafExit=gridExit(cell,ray,edge)+.0002;
                if (crossing) {
                    // The child is worth entering while its finest cell covers more
                    // than the ray's footprint, measured where the child stands.
                    vec3 middle=tierOrigin(tier)*float(octreeConfig.bricksPerAxis*8);
                    float distance=t.x+dt+clamp(dot(middle-q,ray),0.,leafExit)*scale;
                    bool visible=VIXEN_QUERY_RAY_SIZE_COEF<=0. || distance*VIXEN_QUERY_RAY_SIZE_COEF+pc.raySizeBias
                        <tierRefTable[tier].childScale*edge*scale;
                    StoredHit here=StoredHit(g_octreeIdx,node,q,ray);
                    vec3 grid=q, childVelocity=velocity;
                    if (visible && hops<maxTierHops && enterTier(tier,grid,childVelocity,sdfBase)) {
                        ++hops;
                        parked=here;
                        parkedT=t.x+dt;
                        float width=float(octreeConfig.bricksPerAxis*8);
                        vec2 cube=forwardSlabs(-grid,vec3(width)-grid,childVelocity);
                        float start=max(cube.x,0.);
                        span=cube.y-start;
                        t.x+=dt+start;
                        velocity=childVelocity;
                        q0=grid+start*velocity;
                        scale=1./length(velocity);
                        epsilon=octreeConfig.formatId==FORMAT_BINARY ? 0. : .001*scale;
                        floorStep=.0001*scale;
                        limit=step+max(1024,octreeConfig.bricksPerAxis*48);
                        // Cut short by a nearer part: a miss here says nothing of the child.
                        if (t.y-t.x<span) parkedT=-1.;
                        span=min(span,t.y-t.x);
                        dt=last=previous=0.;
                        if (span<=0.) break;
                        continue;
                    }
                    // A coverage bit is no proof of a surface, so it never shadows.
                    if (!shadow && mipHasCoverage(node)) {
                        g_storedHit=here;
                        address=uvec2(0u);
                        bracket=vec2(t.x+dt,t.x+last);
                        return true;
                    }
                    dt+=max(floorStep,leafExit*scale);
                    if (dt>=span) break;
                    previous=0.;
                    continue;
                }
            }
            d=storedStep(q,ray,sdfBase,address);
            if (shadow && !storedResident() && address.x!=0xffffffffu) {
                address.x=0xffffffffu;
                d=gridExit(clamp(q+ray*.0002,vec3(0.),vec3(float(octreeConfig.bricksPerAxis*8)-.0005)),ray,8.)+.0002;
            }
            d*=scale;
            if (address.x==0xffffffffu) {
                dt+=max(floorStep,d);
                if (dt>=span) break;
                previous=0.;
                continue;
            }
        } else if (planet) {
            float lip=recipeLipschitzBound(bodyInstances[owner].recipeId,shape);
            float signedDistance=evalSdf(bodyInstances[owner].recipeId,q,vec3(0),shape);
            d=signedDistance*scale/lip;
            if(step==0 && escapesPlanet(signedDistance,epsilon*lip/scale,length(q),
                                       lip-1.,length(velocity),dot(q,velocity))) return false;
        } else {
#ifdef VIXEN_UBER_RECIPE_SPLICED
            d=evalTileChunk(brickWord(a+9u),q,bodyInstances[owner].parameterStart,fieldChunks)*scale;
#else
            return false;
#endif
            if (fieldEdits!=0u && plant) d=composeDelta(a,toRest(a,origin+dir*(t.x+dt)),d,level);
        }
        if (leaving) {
            if (d<=epsilon) {
                vec3 ray=velocity*scale;
                dt+=max(floorStep,stored ? gridExit(q+ray*.0002,ray,1.)*scale : -d);
                if (dt>=span) return false;
                continue;
            }
            leaving=false;
        }
        if (exact) {
            float pixel=.25*(max(0.,footprint)+max(0.,t.x+dt)*max(0.,VIXEN_QUERY_RAY_SIZE_COEF));
            if (d-pixel<gap) {
                gap=d-pixel;
                closest=dt;
            }
#ifdef VIXEN_RECIPE_EVAL_COUNTERS
            recordRecipeEval(shadow ? RECIPE_EVAL_SHADOW_ANYHIT : RECIPE_EVAL_TRAVERSAL,1u);
            if (!shadow) { recordRecipeNearSurface(d,t.x+dt,VIXEN_QUERY_RAY_SIZE_COEF,false); }
#endif
            if (d>epsilon && previous>0.) {
                if (floorStep>finest && previous+d<dt-last) {
                    floorStep=max(finest,min(floorStep,dt-last)*.25);
                    dt=last+max(floorStep,.98*previous);
                    continue;
                }
                floorStep=min(coarse,2.*floorStep);
            }
        }
        if (d<=epsilon) {
            if (d<0. && previous>0.) dt=mix(last,dt,previous/(previous-d));
            if (plant && occupancyGrid[a+19u]!=0.) {
                vec3 rest=toRest(a,origin+dir*(t.x+dt));
                if (abs(deltaBrick(a,rest,0u,0.))<.0009) {
                    vec3 cell=deltaCoord(a,rest);
                    address=uvec2(uint(abs(occupancyGrid[a+19u])),voxelNumber(min(uvec3(cell),uvec3(7))));
                }
            }
            if (stored) g_storedHit=StoredHit(g_octreeIdx,noMipNode,q0+dt*velocity,velocity*scale);
            bracket=t.x+vec2(dt,last);
            if (exact && bracket.x>range.y) return false;
            if (exact) recordRecipeMarch(bodyInstances[owner].recipeId,local,velocity,bodyInstances[owner].parameterStart,
                bracket.x,scale,d,dt-last,t,1u,shadow);
            return true;
        }
        last=dt;
        previous=d;
        // A distance in this tree knows nothing of the tree in the next leaf.
        dt+=max(floorStep,min(.98*d,leafExit*scale));
        if (exact && last>clear) return false;
        if (dt>span) {
            if (nested) break;
            // A floor step is no proof that the rest of the interval is clear.
            if (exact && last<span && d<=span-last+epsilon) {
                dt=span;
                continue;
            }
            if (exact) recordRecipeMarch(bodyInstances[owner].recipeId,local,velocity,bodyInstances[owner].parameterStart,
                t.x+last,scale,d,dt-last,t,3u,shadow);
            return false;
        }
    }
    // A ray that left the child without a hit sees the mip of the leaf that held it.
    if (parked.octree>=0 && parkedT>=0. && !shadow) {
        g_octreeIdx=parked.octree;
        if (mipHasCoverage(parked.mip)) {
            g_storedHit=parked;
            address=uvec2(0u);
            bracket=vec2(parkedT);
            return true;
        }
    }
    if (exact) {
        // Out of steps within a quarter pixel: the pixel holds that surface.
        bool held=gap<=0. && closest<=clear;
        recordRecipeMarch(bodyInstances[owner].recipeId,local,velocity,bodyInstances[owner].parameterStart,
            t.x+(held ? closest : last),scale,previous,floorStep,t,held ? 1u : 2u,shadow);
        if (held) {
            bracket=vec2(t.x+closest);
            return true;
        }
    }
    if (dt<span) ++g_recipeTraceExhaustedRays;
    return false;
}
#endif
