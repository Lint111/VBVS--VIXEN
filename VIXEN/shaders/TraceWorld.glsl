#include "RayFootprint.glsl"
// The application binds a complete recipe snapshot with both views of the
// same resident parts. Only projection and hit mode differ between queries.
#ifndef TRACEWORLD_GLSL
#define TRACEWORLD_GLSL

// ============================================================================
// Deterministic nearest-hit ordering shared by every scene and traversal path:
// smaller distance wins; on an exact distance tie, the lower bodyInstances[]
// slot wins. That slot is also the TLAS custom instance index and the instance
// id written to hit records, so every path resolves the same key.
bool isCloserHit(float candidateT, uint candidateInstIdx, float bestT, uint bestInstIdx) {
    if (bestInstIdx == 0xFFFFFFFFu) return true;
    if (candidateT < bestT) return true;
    return candidateT == bestT && candidateInstIdx < bestInstIdx;
}

// ============================================================================
// WorldHit - what the march produces at a hit
// ============================================================================
// Carries everything the shade path (computeLighting) reads: tinted color,
// normal, hit distance, roughness, plus the brick/voxel identity used by the
// pick/ID output image. Mirrors main()'s pre-extraction "best*" accumulator
// locals exactly.
struct WorldHit {
    vec3  color;
    vec3  normal;
    float t;
    float roughness;
    uint  brickIndex;
    uint  voxelIdx;
    // M3 round 3 (2026-07-14): which body instance produced the winning nearest-hit --
    // a Cornell-demo diagnostic aid (localizing a stray out-of-bounds hit found by a CPU
    // HitRecord readback) mirroring M1 round 4's own now-removed g_cornellDiagWinnerInstIdx
    // technique, but carried as a real WorldHit field this time instead of a separate
    // shader global, and left permanently available (cheap, always-written) rather than
    // scaffolded in/out per round. 0xFFFFFFFFu when anyHit is false (no winner).
    uint  instIdx;
    // M11.2 (2026-07-18): winning instance's emission intensity, carried straight off
    // BodyInstance.emission (or the recipe's own emission output, see TraceWorld's instance loop)
    // -- 0.0 for every non-emissive body. Lets the primary-hit shade pass add a
    // self-lit term for the Cornell ceiling light without a new SEM_* channel or any
    // change to the light-tree/GI path, which already samples emission independently.
    float emission;
    // Round 9: does the pixel's FINAL winning hit come off the far-field mip-resolve
    // path? NOT the same as "some far-field candidate won its own per-instance
    // isCloserHit compare" (the round-8-located [FarFieldWon] conflation) -- this
    // rides bestInstIdx's actual selection, so a later non-far-field instance
    // overwriting the winner also overwrites/clears this. false when anyHit is false.
    bool wasFarField;
    // Regime-3 compositing (VIXEN_REGIME3_COMPOSITE), part 2: residual transmittance
    // left over from a regime-3 accumulation-walk winner (g_lastRegime3ResidualT's
    // header comment, SceneBindings.glsl) -- 1.0 (no coverage contributed, blend is a
    // no-op) whenever the winner did NOT come from that walk, INCLUDING every flag-off
    // boot (the global is never written away from 1.0 there). behindColor is the
    // SAME-PASS second-nearest candidate's color (see the instance loop's secondBest
    // bookkeeping below) -- vec3(0.0) when no second candidate existed this frame.
    float residualT;
    vec3  behindColor;
    // E1-T1 probe-only terminal classification; not serialized into HitRecord.
    uint footprintRegime;
    uint sourceMask;
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    uint materialId;
#endif
};

#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
ivec2 g_primaryTilePixel;
#endif

#include "DistanceBricks.glsl"

// The resolver must use the exact shell selected before both projections.
uint instanceFieldRecipe(int index, uint recipeId) {
    if (!hasPartDirectory()) return recipeId;
    return brickWord(brickWord(brickHeader()+20u)+uint(index));
}

bool instanceRay(BodyInstance inst, uint instanceIndex, vec3 rayOrigin, vec3 rayDir,
                 out vec3 instOrigin, out vec3 instDir, out float worldUnitsPerInstUnit,
                 out float conservativeSdfStepScale, out bool preserveLegacyProcedural) {
    const bool axisAlignedUniform = instanceIsAxisAlignedUniformScale(instanceIndex);
    // Preserve world-space-authored procedural paths on their original ray
    // sequence: legacy recipes 0/1 carry their former worldPos as translation,
    // while identity Cornell recipes retain world-space bounds. Localizing
    // either path can move thresholded capture pixels through rounding alone.
    preserveLegacyProcedural = inst.providerKind == PROVIDER_PROCEDURAL &&
        axisAlignedUniform &&
        instanceUniformAxisScale(instanceIndex) == 1.0 &&
        (inst.recipeId < 2u ||
         all(equal(instanceTranslation(instanceIndex), vec3(0.0))));
    const vec3 worldRayDirection = preserveLegacyProcedural ? rayDir : normalize(rayDir);
    instOrigin = preserveLegacyProcedural
        ? rayOrigin
        : instanceWorldToLocalPoint(instanceIndex, rayOrigin);
    const vec3 instRayVector = axisAlignedUniform
        ? worldRayDirection
        : instanceWorldToLocalVector(instanceIndex, worldRayDirection);
    const float instRayScale = axisAlignedUniform ? 1.0 : length(instRayVector);
    if (instRayScale <= 1e-20) return false;  // singular/degenerate instance transform
    instDir = axisAlignedUniform ? worldRayDirection : instRayVector / instRayScale;
    worldUnitsPerInstUnit = axisAlignedUniform
        ? instanceUniformAxisScale(instanceIndex)
        : 1.0 / instRayScale;
    conservativeSdfStepScale = axisAlignedUniform
        ? 1.0
        : min(instanceMinimumAxisScale(instanceIndex) * instRayScale, 1.0);
    return true;
}

// Fetch the same declared output used for the light tree. The linked
// directory is empty for non-emitting bodies.
float voxelEmission(uint owner,vec3 world) {
    uint base=brickWord(brickHeader()-19u);
    uint link=brickWord(base+2u*owner);
    float peak=0.;
    while (link!=0u) {
        uint part=partAddress((link-brickWord(base+2u*owner+1u))/2u);
        vec3 lo=brickVector(part);
        vec3 q=(world-lo)/(brickVector(part+4u)-lo);
        if (all(greaterThanEqual(q,vec3(0.))) && all(lessThanEqual(q,vec3(1.)))) {
            uvec3 v=min(uvec3(q*64.),uvec3(63));
            uint pages=brickWord(base+link);
            uint page=brickWord(base+pages+(v.x/8u+8u*(v.y/8u)+64u*(v.z/8u)));
            if (page!=0u) peak=max(peak,occupancyGrid[base+page+((v.x&7u)+8u*(v.y&7u)+64u*(v.z&7u))]);
        }
        link=brickWord(base+link+1u);
    }
    return peak;
}

// Retain the local root through reduction. Reconstructing it from the
// scaled world depth can move a gradient tap by an ulp at a cut.
// The stored hit being resolved. A caller that has only a point leaves the
// octree at -1 and gets the deepest resident tree that holds the point.
StoredHit targetStored=StoredHit(-1,noMipNode,vec3(0.),vec3(0.));
StoredHit storedAt(int octree, vec3 local, vec3 dir) {
    g_octreeIdx=octree;
    float width=float(octreeConfig.bricksPerAxis*8);
    StoredHit at=StoredHit(octree,noMipNode,(octreeConfig.worldToLocal*vec4(local,1.)).xyz*width,
        normalize(mat3(octreeConfig.worldToLocal)*dir));
    if (tierRefTable.length()==0) return at;
    for (int hop=0;hop<maxTierHops;++hop) {
        uint node,tier,sdfBase;
        float edge;
        width=float(octreeConfig.bricksPerAxis*8);
        if (!nestedLeaf(clamp(at.grid+at.ray*.0002,vec3(0.),vec3(width-.0005)),node,tier,edge)) break;
        vec3 grid=at.grid, ray=at.ray;
        if (!enterTier(tier,grid,ray,sdfBase)) {
            at.mip=node;
            break;
        }
        width=float(octreeConfig.bricksPerAxis*8);
        if (any(lessThan(grid,vec3(-.01))) || any(greaterThan(grid,vec3(width+.01)))) {
            g_octreeIdx=at.octree;
            at.mip=node;
            break;
        }
        at=StoredHit(g_octreeIdx,noMipNode,grid,normalize(ray));
    }
    return at;
}

vec3 resolveField(uint a, uint index, VisibilityRoot root, vec3 origin, vec3 dir, bool needNormal,
                  out vec3 normal, out uint material, out float emission, out float roughness) {
    BodyInstance inst = bodyInstances[index];
    uint recipe = instanceFieldRecipe(int(index), inst.recipeId);
    vec3 ro, rd;
    float units, scale;
    bool world;
    instanceRay(inst, index, origin, dir, ro, rd, units, scale, world);
    vec3 p = ro + rd * root.t;
    vec3 color = bodyTint(inst);
    roughness = .5;
    emission = inst.emission;
    material = 0u;
    normal = vec3(0.0);
    uint kind=brickWord(a+10u);
    if (kind==4u) {
        StoredHit at=targetStored;
        if (at.octree<0) at=storedAt(int(inst.octreeIndex),p,rd);
        g_octreeIdx=at.octree;
        int side=octreeConfig.bricksPerAxis;
        vec3 grid=at.grid, ray=at.ray;
        if (at.mip!=noMipNode || !storedResident()) {
            ivec3 cell=ivec3(clamp(grid+ray*.0002,vec3(0.),vec3(float(side*8)-.0005)));
            int level;
            uint node=at.mip!=noMipNode ? at.mip : storedMipNode(cell/8,level);
            vec3 albedo;
            float intensity;
            if (node!=noMipNode && shadeFromMipSample(node,albedo,normal,intensity)) {
                color*=albedo;
                if (intensity>0.) emission=intensity;
            }
            if (needNormal) normal=instanceLocalToWorldNormal(index,normal);
            return color;
        }
        if (octreeConfig.formatId==FORMAT_BINARY) {
            vec3 cell=clamp(floor(grid+ray*.0002),vec3(0),vec3(side*8-1));
            uint indexInGrid=_gridToLookupIdx(ivec3(cell)/8,side);
            uint slot=brickLookup[octreeConfig.brickLookupBase+indexInGrid];
            if (slot==0xffffffffu) return color;
            uint brick=uint(octreeConfig.brickArrayBase)+slot;
            material=brickData[brick*VX_VOXELS_PER_BRICK+voxelNumber(uvec3(cell))];
            if (material<uint(materials.length())) {
                color*=materials[material].albedo;
                roughness=materials[material].roughness;
            }
            vec3 offset=grid-cell-.5;
            vec3 d=abs(offset);
            int axis=d.x>=max(d.y,d.z) ? 0 : (d.y>=d.z ? 1 : 2);
            normal[axis]=ray[axis]>0. ? -1. : 1.;
        } else {
            vec3 albedo;
            float intensity;
            sampleHitShadingChannels(grid,vec3(1.),.5,albedo,roughness,intensity);
            color*=albedo;
            if (intensity>0.) emission=intensity;
            if (needNormal) normal=sdfGradientStored(grid,g_octreeIdx);
        }
        if (needNormal) normal=instanceLocalToWorldNormal(index,normal);
        return color;
    }
    if (kind==1u || kind==2u) {
        vec3 rest=toRest(a,origin+dir*(root.t*units));
        vec3 q=organPos(a,rest);
        float e=.001;
        vec3 h=vec3(e,0,0);
        vec3 gradient=vec3(bud(q+h.xyy)-bud(q-h.xyy),bud(q+h.yxy)-bud(q-h.yxy),
                           bud(q+h.yyx)-bud(q-h.yyx));
        vec3 n=organBasis(a)*(gradient*vec3(.71,1.,.71)/brickVector(a+20u));
        if (occupancyGrid[a+19u]!=0.) {
            if (abs(deltaBrick(a,rest,0u,0.))<.0009) {
                n=vec3(deltaBrick(a,rest+h.xyy,0u,0.)-deltaBrick(a,rest-h.xyy,0u,0.),
                       deltaBrick(a,rest+h.yxy,0u,0.)-deltaBrick(a,rest-h.yxy,0u,0.),
                       deltaBrick(a,rest+h.yyx,0u,0.)-deltaBrick(a,rest-h.yyx,0u,0.));
            }
        }
        normal=normalize(vec3(n.x,n.y-wind(a)*n.x,n.z));
        return kind==2u ? color : color*vec3(.65,.48,.28);
    }
    // Preserve the instance channel when no recipe output was supplied.
    float declared=voxelEmission(index,origin+dir*(root.t*units));
    if (declared>0.) emission=declared;
    if (recipe < 2u) {
        vec3 q=world ? p-instanceTranslation(index) : p;
        vec3 shape=sphereArguments(inst.parameterStart);
        float freq=shape.z;
        vec3 s=sin(q*freq);
        normal=normalize(normalize(q)+shape.y*freq*cos(q*freq)*s.yzx*s.zxy);
    }
#ifdef VIXEN_UBER_RECIPE_SPLICED
    else {
        if (needNormal) {
            normal = IsProxy(root) ? normalize(-rd) : normalize(
                recipeEntryFaceGradient(recipe, ro, rd, root.t, root.outsideT, inst.parameterStart));
        }
#ifdef VIXEN_UBER_RECIPE_MATERIAL
        float radiance;
        recordRecipeEval(RECIPE_EVAL_MATERIAL, 1u);
        evalRecipeField(recipe, p, inst.parameterStart, material, radiance);
        if (radiance > 0.0) emission = radiance;
        if (material != 0u && material < materials.length()) color *= materials[material].albedo;
#endif
    }
#endif
    if (needNormal && !world) normal = instanceLocalToWorldNormal(index, normal);
    return color;
}
bool isPointLightSourceInstance(uint instanceIndex, BodyInstance inst, vec3 sourcePosition) {
    if (inst.emission <= 0.0) return false;
    vec3 instanceOrigin = instanceLocalToWorldPoint(instanceIndex, vec3(0.0));
    vec3 instanceCenter = instanceLocalToWorldPoint(instanceIndex, vec3(0.5));
    return all(lessThanEqual(abs(instanceOrigin - sourcePosition), vec3(1e-3))) ||
           all(lessThanEqual(abs(instanceCenter - sourcePosition), vec3(1e-3)));
}

struct Candidates {
    uint first;
    uint end;
    uint entries;
    float z;
    float dz;
    uint coverage;
};

Candidates binCandidates(uint offsets, uint entries, uint cell, float z, float dz) {
    return Candidates(brickWord(offsets+cell),brickWord(offsets+cell+1u),entries,z,dz,0u);
}

// Rays without a matching projection (probe or finite light) see the
// complete resident stream. They use the same reduction and distance field.
Candidates residentParts() {
    if (!hasPartDirectory()) return Candidates(0u,0u,0u,0.,0.,0u);
    return Candidates(0u,brickWord(brickHeader()-7u),0xffffffffu,0.,0.,0u);
}

Candidates lightCandidates(vec3 origin, vec3 dir, vec3 direction, bool point) {
    if (!hasPartDirectory()) return Candidates(0u,0u,0u,0.,0.,0u);
    uint h = brickHeader();
    if (point || any(notEqual(direction,brickVector(h+12u)))) return residentParts();
    if (brickWord(h-24u)!=0u) {
        uint base=h-542u;
        vec2 plane=vec2(dot(origin,brickVector(base+512u)),dot(origin,brickVector(base+515u)));
        uvec2 cell=uvec2(0);
        for (uint bit=128u;bit>0u;bit>>=1u) {
            uvec2 idx=cell+bit;
            vec2 edge=vec2(occupancyGrid[base+idx.x],occupancyGrid[base+256u+idx.y]);
            cell=mix(cell,idx,greaterThanEqual(plane,edge));
        }
        return binCandidates(brickWord(h+2u),brickWord(h+3u),cell.x+256u*cell.y,dot(origin,dir),1.);
    }
    vec2 uv = vec2(dot(origin,brickVector(h+4u))+occupancyGrid[h+7u],
                   dot(origin,brickVector(h+8u))+occupancyGrid[h+11u]);
    if (any(lessThan(uv,vec2(0.))) || any(greaterThanEqual(uv,vec2(256.))))
        return Candidates(0u,0u,0u,0.,0.,0u);
    Candidates solar=binCandidates(brickWord(h+2u),brickWord(h+3u),uint(uv.x)+256u*uint(uv.y),dot(origin,dir),1.);
    uvec2 cell=uvec2(uv*4.)&3u;
    solar.coverage=1u<<(16u+cell.x+4u*cell.y);
    return solar;
}

// Read four independent bounds before following any escape. The packet
// contains only directory records, never speculative evaluator reads.
// x = jump target on a cell miss, y = hit key for a terminal.
uvec2 classifyNode(uint node,vec3 origin,vec3 dir,vec2 range) {
    uint tag=brickWord(node+7u),link=brickWord(node+3u);
    bool cell=(tag&0x80000000u)!=0u;
    vec2 interval=forwardSlabs(brickVector(node)-origin,brickVector(node+4u)-origin,dir);
    bool overlap=max(interval.x,range.x)<=min(interval.y,range.y);
    return uvec2(cell && !overlap ? link : 0u,
                 !cell && overlap ? (link<<16u)|tag : 0xffffffffu);
}

// A loose octant can overlap its neighbours. Retain the first four
// intersected terminals by priority in registers. On overflow continue
// strictly after the last emitted rank, with the new nearest distance.
// Neither first-blocker requests nor clipped march steps may be reordered.
uvec4 rankedHits(uint end, vec3 origin, vec3 dir, vec2 range, uint after, out bool more) {
    uvec4 keys=uvec4(0xffffffffu);
    more=false;
    uint base=brickWord(brickHeader()-8u);
    for (uint i=0u;i<end;) {
        uint first=i;
        uvec2 a=classifyNode(base+8u*i,origin,dir,range);
        uvec2 b=classifyNode(base+8u*min(i+1u,end-1u),origin,dir,range);
        uvec2 c=classifyNode(base+8u*min(i+2u,end-1u),origin,dir,range);
        uvec2 d=classifyNode(base+8u*min(i+3u,end-1u),origin,dir,range);
        // An escape passes every descendant's escape. Ignore descendants
        // in this packet even when a closed boundary touched their box.
        uint ab=max(a.x,b.x), abc=max(ab,c.x);
        uvec4 batch=uvec4(a.y,b.y,c.y,d.y);
        uvec4 indices=first+uvec4(0,1,2,3);
        bvec4 live=greaterThanEqual(indices,uvec4(0u,a.x,ab,abc));
        uint mask=uint(live.x && a.y!=0xffffffffu)
                 |(uint(live.y && b.y!=0xffffffffu)<<1u)
                 |(uint(live.z && c.y!=0xffffffffu)<<2u)
                 |(uint(live.w && d.y!=0xffffffffu)<<3u);
        mask&=(1u<<min(4u,end-first))-1u;
        i=max(i+4u,max(abc,d.x));
        while (mask!=0u) {
            uint key=batch[findLSB(mask)];
            mask&=mask-1u;
            if (key<after) continue;
            uint p=partAddress(key&65535u);
            uint kind=brickWord(p+10u);
            if ((fieldKinds&6u)!=0u && (kind==1u || kind==2u)) {
                vec3 local,velocity;
                vec2 t=range;
                if (!clipOrgan(p,origin,dir,t,local,velocity)) continue;
            }
            more=more || keys.w!=0xffffffffu;
            keys=min(keys,max(uvec4(0u,keys.xyz),uvec4(key)));
        }
    }
    return keys;
}

uvec2 targetAddress;
uint targetPart=0xffffffffu;
uint targetSummary=noSummary;
// Every ray tests every part, including the object it left. The caller
// starts it clear of that surface with surfaceClearance.
bool traceCandidates(Candidates list, vec3 origin, vec3 dir, vec2 range, bool anyHit,
                     bool point, vec3 source, float footprint, out uint owner, out vec2 best) {
    uvec4 pending=uvec4(0xffffffffu);
    uint after=0u;
    bool more=true;
    best = vec2(range.y);
    owner = 0xffffffffu;
    targetSummary=noSummary;
    for (uint i=list.first; i<list.end; ++i) {
        uint part = i;
        if (list.entries==0xffffffffu) {
            if (pending.x==0xffffffffu) {
                if (!more) break;
                pending=rankedHits(list.end,origin,dir,vec2(range.x,best.x),after,more);
                if (pending.x==0xffffffffu) break;
            }
            part=pending.x&65535u;
            after=pending.x+1u;
            pending=uvec4(pending.yzw,0xffffffffu);
        } else if (list.entries!=0u) {
            uint entry = list.entries+2u*i;
            float stopZ = list.z+best.x*list.dz;
            if (occupancyGrid[entry+1u]>stopZ+.00002*max(1.,abs(stopZ))) break;
            part = brickWord(entry);
            if (brickWord(brickHeader()+15u)<=65536u) {
                if (list.coverage!=0u && (part&list.coverage)==0u) continue;
                part&=65535u;
            }
        }
        uint a = partAddress(part);
        uint body = brickWord(a+7u);
#if defined(VIXEN_PRIMARY_TILE_CANDIDATES) || defined(VIXEN_TEST_DISABLE_PRIMARY_TILE_CANDIDATES)
        // Only camera rays consult the previous frame's visibility mask.
        if (!anyHit && isInstanceSkippedForPrimary(int(body))) continue;
#endif
        if (point && isPointLightSourceInstance(body,bodyInstances[body],source)) continue;
        // Use the same cone for every kind of query. A coarse colour may
        // replace a subpixel material, but it cannot prove occlusion.
        vec2 outer=partInterval(a,origin,dir);
        if (max(range.x,outer.x)>min(best.x,outer.y)) continue;
        float width=max(0.,footprint)+max(0.,outer.x)*max(0.,VIXEN_QUERY_RAY_SIZE_COEF);
        uint summary=summaryLevel(part,width);
        if (anyHit && !point) {
            uint j=summary==noSummary ? treeTerminal(part) : summary;
            vec3 lo,hi;
            if (summarySolid(j,lo,hi)) {
                vec2 solid=forwardSlabs(lo-origin,hi-origin,dir);
                if (max(solid.x,range.x)<min(solid.y,range.y)) {
                    targetPart=part;
                    best=solid;
                    return true;
                }
            }
        }
        vec2 candidate;
        uvec2 address;
        bool struck=tracePart(a,origin,dir,vec2(range.x,best.x),footprint,anyHit,candidate,address);
#ifdef VIXEN_GPU_TRACE_HOOKS
        if (!anyHit) instanceIterCount[body]=g_partSteps;
#endif
        if (!struck) continue;
        if (anyHit) {targetPart=part; return true;}
        if (isCloserHit(candidate.x,body,best.x,owner)) {
            targetSummary=summary;
            targetAddress=address;
            targetPart=part;
            if (tierRefTable.length()>0) targetStored=g_storedHit;
            best=candidate;
            owner=body;
        }
    }
    return owner!=0xffffffffu;
}

#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
// Bin scatters every projected box (one pixel jitter apron) in ascending
// forward depth. Its first entry is the outer beam minimum. Refine that
// entry with this pixel's closed slab interval. The second bound covers
// ALL remaining parts, even when the center of this tile missed a wire.
float beamStart(inout Candidates list, vec3 origin, vec3 dir, float nearT) {
    if (list.first >= list.end || list.entries == 0u || !(list.dz > 0.))
        return nearT;
    uint first = list.entries + 2u*list.first;
    uint a = partAddress(brickWord(first) & (brickWord(brickHeader()+15u)<=65536u ? 65535u : 0xffffffffu));
    vec2 edge = forwardSlabs(brickVector(a)-origin,brickVector(a+4u)-origin,dir);
    if (edge.x > edge.y) ++list.first; // identical rejection to tracePart
    float t = edge.x <= edge.y ? edge.x : 3.402823e38;
    if (first + 2u < list.entries + 2u*list.end) {
        float z = occupancyGrid[first+3u];
        if (isnan(z) || isinf(z)) return nearT;
        t = min(t,z/list.dz);
    } else if (list.first == list.end) return nearT;
    return max(nearT,t - 2e-5*max(1.,abs(t)));
}
#endif

bool TraceWorld(vec3 origin, vec3 dir, float tmin, float tmax, out WorldHit hit) {
#ifdef VIXEN_PRIMARY_TILE_CANDIDATES
    uint h = brickHeader();
    uvec2 tile = uvec2(g_primaryTilePixel) / uint(occupancyGrid[h+19u]);
    Candidates list = binCandidates(brickWord(h+16u),brickWord(h+17u),
        tile.x+tile.y*brickWord(h+18u),0.,dot(dir,pc.cameraDir));
    uvec2 subcell=(uvec2(g_primaryTilePixel)*4u/uint(occupancyGrid[h+19u]))&3u;
    list.coverage=1u<<(16u+subcell.x+4u*subcell.y);
    tmin = beamStart(list,origin,dir,tmin);
#else
    Candidates list = residentParts();
#endif
    uint owner;
    vec2 best;
    bool found = traceCandidates(list,origin,dir,vec2(tmin,tmax),false,false,vec3(0.),pc.raySizeBias,owner,best);
    hit.color = vec3(0.);
    hit.normal = vec3(0.,1.,0.);
    hit.t = best.x;
    hit.roughness = .5;
    hit.brickIndex = 0u;
    hit.voxelIdx = 0u;
    hit.instIdx = owner;
    hit.emission = 0.;
    hit.wasFarField = false;
    hit.residualT = 1.;
    hit.behindColor = vec3(0.);
    hit.footprintRegime = 1u;
    hit.sourceMask = uint(found);
    uint material = 0u;
    if (found) {
        vec2 local = best * length(instanceWorldToLocalVector(owner,dir));
        VisibilityRoot root = VisibilityRoot(local.x,local.y,0u,1u);
        hit.color = resolveField(partAddress(targetPart),owner,root,origin,dir,true,hit.normal,material,hit.emission,hit.roughness);
        if (targetSummary!=noSummary) hit.color=summaryColour(targetSummary);
        targetStored.octree=-1;
        hit.brickIndex=targetAddress.x;
        hit.voxelIdx=targetAddress.y;
    }
#ifdef VIXEN_UBER_RECIPE_MATERIAL
    hit.materialId = material;
#endif
    return found;
}

// Distance along the normal that clears the march tolerance of the surface
// a ray leaves. It depends on numerical precision only.
float surfaceClearance(uint part, float configured, vec3 n, vec3 wi, float footprint) {
    uint a=partAddress(part), owner=brickWord(a+7u);
    float base=max(configured,.0004*instanceMinimumAxisScale(owner));
    if ((fieldKinds&8u)!=0u && brickWord(a+10u)==3u) {
        vec3 shape=sphereArguments(bodyInstances[owner].parameterStart);
        float scale=1./length(instanceWorldToLocalVector(owner,n));
        base=max(base,2.*min(.55,.0001*shape.x*scale)*recipeLipschitzBound(bodyInstances[owner].recipeId,shape));
    }
    return storedSdfShadowOriginBias(owner,base,n,wi,footprint);
}

bool brickShadow(vec3 origin, vec3 dir, float tmin, float tmax, bool point, vec3 source, float footprint) {
    uint owner;
    vec2 best;
    bool blocked = traceCandidates(lightCandidates(origin,dir,source,point),origin,dir,
        vec2(tmin,tmax),true,point,source,footprint,owner,best);
    g_lastShadowCompositionRegime = 1u;
    g_lastShadowCompositionSourceMask = uint(blocked);
    return blocked;
}

bool TraceWorldShadow(vec3 origin, vec3 dir, float tmin, float tmax) {
    return brickShadow(origin,dir,tmin,tmax,false,dir,0.);
}
bool TraceWorldShadowToPoint(vec3 origin, vec3 dir, float tmin, float tmax, vec3 source) {
    return brickShadow(origin,dir,tmin,tmax,true,source,0.);
}
#endif
