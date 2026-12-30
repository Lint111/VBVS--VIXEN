// Storage readers for the shared part traversal. Grid samples are at integer
// voxel coordinates. OctreeConfig describes the active compact channel pool.
#ifndef STORED_SDF_GLSL
#define STORED_SDF_GLSL

// ---------------------------------------------------------------------------
// Internal helper: convert a brick-grid 3D coordinate to a flat uint32 index
// into brickLookup[]. Returns 0xFFFFFFFFu for out-of-grid coords.
// bpa = bricksPerAxisSdf = octree.bricksPerAxis for the SDF grid.
// ---------------------------------------------------------------------------
uint _gridToLookupIdx(ivec3 brickCoord, int bpa) {
    if (any(lessThan(brickCoord, ivec3(0))) ||
        any(greaterThanEqual(brickCoord, ivec3(bpa)))) {
        return 0xFFFFFFFFu;
    }
    return uint(brickCoord.z * bpa * bpa + brickCoord.y * bpa + brickCoord.x);
}

// ---------------------------------------------------------------------------
// channelBaseFloats: return the channelBaseFloats for a semantic in the active
// OctreeConfig, or 0xFFFFFFFFu if the semantic is not present.
// Scans octreeConfig.channels[0..channelCount-1] (.x = semanticId, .z = channelBaseFloats).
// ---------------------------------------------------------------------------
uint channelBaseFloats(uint sem) {
    for (uint i = 0u; i < octreeConfig.channelCount; ++i) {
        if (octreeConfig.channels[i].x == sem) return octreeConfig.channels[i].z;
    }
    return 0xFFFFFFFFu;
}

// ---------------------------------------------------------------------------
// Internal helper: sample a single float from the channel pool at a given
// brick and voxel slot.
//   channelBase : channelBaseFloats for the desired channel (from channelBaseFloats())
//   gridCoord   : grid voxel coordinate (x,y,z in [0, bpa*8-1] per axis)
//   comp        : component index within the channel's elemCount (0 for scalars)
//   octreeIdx   : index into configs[]
// Returns 1e9 for unallocated bricks (sentinel, mirrors old _sampleSdfVoxel).
// Returns 1e9 if channelBase == 0xFFFFFFFFu (channel absent).
// ---------------------------------------------------------------------------
float _samplePoolVoxel(uint channelBase, ivec3 gridCoord, int comp, int octreeIdx) {
    if (channelBase == 0xFFFFFFFFu) return 1e9;

    int bpa = int(configs[octreeIdx].bricksPerAxisSdf);
    if (bpa <= 0 || any(lessThan(gridCoord,ivec3(0)))) return 1e9;

    // Grid coordinate → brick coordinate (which 8^3 brick?)
    ivec3 brickCoord   = gridCoord / 8;
    // Voxel coordinate within that brick (0..7 per axis)
    ivec3 voxelInBrick = gridCoord - brickCoord * 8;

    // Look up the brick index in the dense per-octree sub-table.
    uint flatLookup = _gridToLookupIdx(brickCoord, bpa);
    if (flatLookup == 0xFFFFFFFFu) return 1e9;  // out of grid

    // Each octree's sub-table is bpa^3 entries; sub-tables are appended at an
    // EXACT PREFIX SUM stamped by the CPU concatenation (ConcatenateSdf/
    // ConcatenateSdfWithMips) into brickLookupBase — NOT octreeIdx*bpa^3, which
    // silently assumed every concatenated octree shared one uniform bpa (wrong
    // whenever bpa differs across octrees, e.g. Cornell's bpa=16 walls mixed
    // with bpa=2 bodies — see OctreeConfig.brickLookupBase's doc comment).
    uint lookupBase = configs[octreeIdx].brickLookupBase;
    uint brickIdx   = brickLookup[lookupBase + flatLookup];
    if (brickIdx == 0xFFFFFFFFu) return 1e9;  // unallocated brick

    // Pool addressing:
    //   channelPool[poolBrickBase + brickIdx*brickStrideFloats + channelBase + comp*512 + voxelIdx]
    uint poolBase   = configs[octreeIdx].poolBrickBase;   // float-element offset of octree's data
    uint stride     = configs[octreeIdx].brickStrideFloats;
    uint voxelIdx   = uint(voxelInBrick.z * 64 + voxelInBrick.y * 8 + voxelInBrick.x);
    return channelPool[poolBase + brickIdx * stride + channelBase + uint(comp) * VX_VOXELS_PER_BRICK + voxelIdx];
}

#ifdef VIXEN_SHELL_NORMALS
// Baked normals occupy the additive tail of each compact shell brick.  The
// descriptor is carried in OctreeConfig's reserved words so flag-off configs
// retain the original channel-pool ABI and addressing.
bool _sampleShellNormalVoxel(ivec3 gridCoord, int octreeIdx, out vec3 normal) {
    normal = vec3(0.0, 1.0, 0.0);
    uint normalOffset = configs[octreeIdx]._tailPad[1];
    uint normalStride = configs[octreeIdx]._tailPad[2];
    if (configs[octreeIdx]._tailPad[3] == 0u || normalStride == 0u) return false;
    int bpa = int(configs[octreeIdx].bricksPerAxisSdf);
    if (bpa <= 0 || any(lessThan(gridCoord, ivec3(0))) ||
        any(greaterThanEqual(gridCoord, ivec3(bpa * 8)))) return false;

    ivec3 brickCoord = gridCoord / 8;
    ivec3 local = gridCoord - brickCoord * 8;
    uint flatLookup = _gridToLookupIdx(brickCoord, bpa);
    if (flatLookup == 0xFFFFFFFFu) return false;
    uint brickIdx = brickLookup[configs[octreeIdx].brickLookupBase + flatLookup];
    if (brickIdx == 0xFFFFFFFFu) return false;
    uint voxel = uint(local.z * 64 + local.y * 8 + local.x);
    if (voxel / 2u >= normalStride) return false;
    uint word = floatBitsToUint(channelPool[configs[octreeIdx].poolBrickBase +
                                            brickIdx * configs[octreeIdx].brickStrideFloats +
                                            normalOffset + voxel / 2u]);
    uint packed = (voxel & 1u) == 0u ? (word & 0xffffu) : (word >> 16u);
    vec2 p = vec2(float(packed & 0xffu), float((packed >> 8u) & 0xffu)) / 255.0 * 2.0 - 1.0;
    float z = 1.0 - abs(p.x) - abs(p.y);
    if (z < 0.0) {
        p = vec2((1.0 - abs(p.y)) * (p.x < 0.0 ? -1.0 : 1.0),
                 (1.0 - abs(p.x)) * (p.y < 0.0 ? -1.0 : 1.0));
    }
    normal = normalize(vec3(p, z));
    return true;
}

bool sampleShellNormalTrilinear(vec3 gridPos, int octreeIdx, out vec3 normal) {
    vec3 f = fract(gridPos);
    ivec3 i = ivec3(floor(gridPos));
    vec3 n000, n100, n010, n110, n001, n101, n011, n111;
    bool valid = _sampleShellNormalVoxel(i, octreeIdx, n000) &&
                 _sampleShellNormalVoxel(i + ivec3(1,0,0), octreeIdx, n100) &&
                 _sampleShellNormalVoxel(i + ivec3(0,1,0), octreeIdx, n010) &&
                 _sampleShellNormalVoxel(i + ivec3(1,1,0), octreeIdx, n110) &&
                 _sampleShellNormalVoxel(i + ivec3(0,0,1), octreeIdx, n001) &&
                 _sampleShellNormalVoxel(i + ivec3(1,0,1), octreeIdx, n101) &&
                 _sampleShellNormalVoxel(i + ivec3(0,1,1), octreeIdx, n011) &&
                 _sampleShellNormalVoxel(i + ivec3(1,1,1), octreeIdx, n111);
    if (!valid) {
        normal = vec3(0.0, 1.0, 0.0);
        return false;
    }
    vec3 x00 = mix(n000, n100, f.x);
    vec3 x10 = mix(n010, n110, f.x);
    vec3 x01 = mix(n001, n101, f.x);
    vec3 x11 = mix(n011, n111, f.x);
    normal = normalize(mix(mix(x00, x10, f.y), mix(x01, x11, f.y), f.z));
    return true;
}
#endif

// ---------------------------------------------------------------------------
// _sampleSdfVoxel: backward-compat wrapper — reads the SDF channel (SEM_SDF).
// gridCoord is in voxel units (0 .. bpa*8-1 per axis).
// ---------------------------------------------------------------------------
float _sampleSdfVoxel(ivec3 gridCoord, int octreeIdx) {
    return _samplePoolVoxel(channelBaseFloats(SEM_SDF), gridCoord, 0, octreeIdx);
}

// ---------------------------------------------------------------------------
// _loadTrilinearCell: load the 8 corners of the trilinear stencil at gridPos
// for channel `base` component `comp`, taking a SINGLE-FETCH fast path when
// the whole 2x2x2 cell lies inside one brick (audit A1 / Top action #6).
//
// ~(7/8)^3 ≈ 67% of cells satisfy this: local (voxel-in-brick) coordinate on
// EVERY axis in [0,6] guarantees local+1 stays in [0,7], so the +1 neighbour
// on every axis is still inside the SAME brick — one brickLookup fetch gives
// brickIdx, and all 8 corners are then contiguous pool reads at fixed offsets
// {0,1,8,9,64,65,72,73} from the cell's base voxel (voxelIdx formula is
// z*64+y*8+x, so +1/+8/+64 step exactly one voxel along x/y/z).
//
// Falls back to the original 8 independent _samplePoolVoxel calls (each doing
// its own brickCoord/brickLookup resolution) when the cell straddles a brick
// boundary — those corners may live in different bricks (or an unallocated
// neighbour, preserved as the 1e9 sentinel per corner exactly as before).
//
// `brickIdxOut`/`localOut`/`oneBrickOut` return the resolved brick index
// (0xFFFFFFFFu if unresolved/unallocated), local voxel coordinate, and
// whether the fast path applied, so multi-component callers (color) can
// reuse the SAME brick resolution across components instead of re-running
// _gridToLookupIdx + the brickLookup fetch per component (audit A3).
// ---------------------------------------------------------------------------
void _loadTrilinearCellComp(uint base, vec3 gridPos, int comp, int octreeIdx,
                            out vec3 f, out vec4 z0, out vec4 z1,
                            out uint brickIdxOut, out ivec3 localOut, out bool oneBrickOut) {
    f = fract(gridPos);
    ivec3 i = ivec3(floor(gridPos));
    brickIdxOut = 0xFFFFFFFFu;
    localOut    = ivec3(0);
    oneBrickOut = false;

    // E21-S1: the config readiness bits are published only after the fine-data copy
    // is visible. Pending/absent payloads take the existing mip sentinel path before
    // any brickLookup or channelPool address is calculated.
    if ((configs[octreeIdx]._tailPad[0] & 3u) != 3u || base == 0xFFFFFFFFu) {
        z0 = vec4(1e9);
        z1 = vec4(1e9);
        return;
    }

    int bpa = int(configs[octreeIdx].bricksPerAxisSdf);
    bool inGrid = bpa > 0 &&
                  all(greaterThanEqual(i, ivec3(0))) &&
                  all(lessThan(i, ivec3(bpa * 8)));
    ivec3 brickCoord = inGrid ? (i / 8) : ivec3(-1);
    ivec3 local       = i - brickCoord * 8;
    // Entirely intra-brick iff local+1 stays in [0,7] on every axis, i.e. local<=6.
#ifdef VIXEN_SDF_FORCE_SLOW_TRILINEAR
    // Diagnostic comparison for the capture witness: preserve the same eight
    // tap semantics, but make every corner resolve through brickLookup.
    bool oneBrick = false;
#else
    bool oneBrick = inGrid && all(lessThanEqual(local, ivec3(6)));
#endif
    localOut    = local;
    oneBrickOut = oneBrick;

    if (oneBrick) {
        uint flatLookup = _gridToLookupIdx(brickCoord, bpa);
        uint brickIdx   = brickLookup[configs[octreeIdx].brickLookupBase + flatLookup];
        brickIdxOut = brickIdx;
        if (brickIdx == 0xFFFFFFFFu) {
            z0 = vec4(1e9);
            z1 = vec4(1e9);
            return;  // unallocated brick — same sentinel as the slow path
        }

        uint voxel000 = uint(local.z * 64 + local.y * 8 + local.x);
        uint poolBase = configs[octreeIdx].poolBrickBase +
                        brickIdx * configs[octreeIdx].brickStrideFloats +
                        base + uint(comp) * VX_VOXELS_PER_BRICK + voxel000;
        z0 = vec4(channelPool[poolBase],
                  channelPool[poolBase + 1u],
                  channelPool[poolBase + 8u],
                  channelPool[poolBase + 9u]);
        z1 = vec4(channelPool[poolBase + 64u],
                  channelPool[poolBase + 65u],
                  channelPool[poolBase + 72u],
                  channelPool[poolBase + 73u]);
    } else {
        // Brick-boundary (or out-of-grid) cell: corners may span multiple bricks —
        // keep the original per-corner resolution (each with its own sentinel check).
        z0 = vec4(_samplePoolVoxel(base, i + ivec3(0,0,0), comp, octreeIdx),
                  _samplePoolVoxel(base, i + ivec3(1,0,0), comp, octreeIdx),
                  _samplePoolVoxel(base, i + ivec3(0,1,0), comp, octreeIdx),
                  _samplePoolVoxel(base, i + ivec3(1,1,0), comp, octreeIdx));
        z1 = vec4(_samplePoolVoxel(base, i + ivec3(0,0,1), comp, octreeIdx),
                  _samplePoolVoxel(base, i + ivec3(1,0,1), comp, octreeIdx),
                  _samplePoolVoxel(base, i + ivec3(0,1,1), comp, octreeIdx),
                  _samplePoolVoxel(base, i + ivec3(1,1,1), comp, octreeIdx));
    }
}

// Scalar (comp=0) convenience wrapper — the common case (SDF, roughness, ...).
void _loadTrilinearCell(uint base, vec3 gridPos, int octreeIdx,
                        out vec3 f, out vec4 z0, out vec4 z1) {
    uint brickIdxOut; ivec3 localOut; bool oneBrickOut;
    _loadTrilinearCellComp(base, gridPos, 0, octreeIdx, f, z0, z1, brickIdxOut, localOut, oneBrickOut);
}

// z0 = (c000,c100,c010,c110), z1 = (c001,c101,c011,c111) — see _loadTrilinearCell.
float _interpolateTrilinearCell(vec3 f, vec4 z0, vec4 z1) {
    // A missing corner is 1e9. Lowering mix(a,b,t) to a + t*(b-a)
    // can erase the resident distance b at a brick face, even at t=1.
    // Keep both weights explicit so the empty side cannot create a hit.
    precise vec4 x = vec4(z0.xz,z1.xz)*(1.-f.x) + vec4(z0.yw,z1.yw)*f.x;
    precise vec2 y = x.xz*(1.-f.y) + x.yw*f.y;
    precise float value = y.x*(1.-f.z) + y.y*f.z;
    return value;
}

// ---------------------------------------------------------------------------
// sampleChannelScalarTrilinear: trilinear interpolation of a scalar channel
// at a fractional grid position (in voxel units).
// Returns `missing` when the channel is absent.
//
// Uses the same single-brick fast path as the SDF sampler (audit A3): the
// cell's brick resolution is shared with sampleChannelVec3Trilinear's inner
// loop via _loadTrilinearCellComp, so a hit-shading call site that samples
// both roughness and color resolves the brick lookup on the FIRST call only
// when they hit the same cell (both are called at the SAME gridHit).
// ---------------------------------------------------------------------------
float sampleChannelScalarTrilinear(uint sem, vec3 gridPos, float missing) {
    uint base = channelBaseFloats(sem);
    if (base == 0xFFFFFFFFu) return missing;

    vec3 f; vec4 z0, z1; uint brickIdxOut; ivec3 localOut; bool oneBrickOut;
    _loadTrilinearCellComp(base, gridPos, 0, g_octreeIdx, f, z0, z1, brickIdxOut, localOut, oneBrickOut);
    return _interpolateTrilinearCell(f, z0, z1);
}

// Categorical channels must keep the winning stored id, rather than creating
// an id that was never authored. The generated vocabulary owns the semantic
// dispatch and bit-preserving categorical reduction; this function only
// supplies the eight trilinear corner values and their footprint weights.
float sampleChannelCategoricalTrilinear(uint sem, vec3 gridPos, float missing) {
    uint base = channelBaseFloats(sem);
    if (base == 0xFFFFFFFFu) return missing;

    vec3 f; vec4 z0, z1; uint brickIdx; ivec3 local; bool oneBrick;
    _loadTrilinearCellComp(base, gridPos, 0, g_octreeIdx, f, z0, z1, brickIdx, local, oneBrick);
    float values[16];
    float weights[16];
    values[0] = z0.x; values[1] = z0.y; values[2] = z0.z; values[3] = z0.w;
    values[4] = z1.x; values[5] = z1.y; values[6] = z1.z; values[7] = z1.w;
    weights[0] = (1.0 - f.x) * (1.0 - f.y) * (1.0 - f.z);
    weights[1] = f.x * (1.0 - f.y) * (1.0 - f.z);
    weights[2] = (1.0 - f.x) * f.y * (1.0 - f.z);
    weights[3] = f.x * f.y * (1.0 - f.z);
    weights[4] = (1.0 - f.x) * (1.0 - f.y) * f.z;
    weights[5] = f.x * (1.0 - f.y) * f.z;
    weights[6] = (1.0 - f.x) * f.y * f.z;
    weights[7] = f.x * f.y * f.z;
    // The generated categorical reducer is bit-preserving for stored integer payloads. Recipe
    // output channels are emitted through a float recipe value, however, so MaterialId arrives
    // here as numeric 5.0/8.0. Reduce those numeric categorical values before palette lookup.
    if (sem == SEM_MATERIAL_ID) {
        uint best = 0u;
        float bestWeight = -1.0;
        for (uint i = 0u; i < 8u; ++i) {
            uint candidate = uint(max(values[i], 0.0) + 0.5);
            float total = 0.0;
            for (uint j = 0u; j < 8u; ++j) {
                uint other = uint(max(values[j], 0.0) + 0.5);
                if (other == candidate) total += weights[j];
            }
            if (total > bestWeight) { bestWeight = total; best = candidate; }
        }
        return float(best);
    }
    return sampleChannelValue(sem, values, weights, 8u);
}

// ---------------------------------------------------------------------------
// sampleChannelVec3Trilinear: trilinear interpolation of a 3-component channel
// (e.g. SEM_COLOR). Returns `missing` when the channel is absent.
//
// Resolves the cell's brick/local coordinate ONCE (component 0), then reuses
// that SAME brick index + local-voxel addressing for components 1 and 2 —
// the old version re-ran the full corner resolution (brickCoord math +
// brickLookup fetch) independently per component; 16 of 24 corner chains were
// pure duplicate work since only the `comp*512` pool offset differs (audit A3).
// ---------------------------------------------------------------------------
vec3 sampleChannelVec3Trilinear(uint sem, vec3 gridPos, vec3 missing) {
    uint base = channelBaseFloats(sem);
    if (base == 0xFFFFFFFFu) return missing;

    vec3 f; vec4 z0, z1; uint brickIdx; ivec3 local; bool oneBrick;
    _loadTrilinearCellComp(base, gridPos, 0, g_octreeIdx, f, z0, z1, brickIdx, local, oneBrick);

    vec3 result;
    result.x = _interpolateTrilinearCell(f, z0, z1);

    if (oneBrick) {
        // brickIdx/local already resolved above — remaining components are pure
        // contiguous pool reads at the same voxel offsets, no re-lookup.
        if (brickIdx == 0xFFFFFFFFu) return vec3(1e9);  // unallocated brick (matches per-corner path)
        uint voxel000 = uint(local.z * 64 + local.y * 8 + local.x);
        for (int comp = 1; comp < 3; ++comp) {
            uint poolBase = configs[g_octreeIdx].poolBrickBase +
                            brickIdx * configs[g_octreeIdx].brickStrideFloats +
                            base + uint(comp) * VX_VOXELS_PER_BRICK + voxel000;
            vec4 cz0 = vec4(channelPool[poolBase],
                            channelPool[poolBase + 1u],
                            channelPool[poolBase + 8u],
                            channelPool[poolBase + 9u]);
            vec4 cz1 = vec4(channelPool[poolBase + 64u],
                            channelPool[poolBase + 65u],
                            channelPool[poolBase + 72u],
                            channelPool[poolBase + 73u]);
            result[comp] = _interpolateTrilinearCell(f, cz0, cz1);
        }
    } else {
        // Brick-boundary cell: fall back to the original independent per-component
        // resolution (corners may span multiple bricks per component lookup).
        for (int comp = 1; comp < 3; ++comp) {
            vec3 cf; vec4 cz0, cz1; uint cBrickIdx; ivec3 cLocal; bool cOneBrick;
            _loadTrilinearCellComp(base, gridPos, comp, g_octreeIdx, cf, cz0, cz1, cBrickIdx, cLocal, cOneBrick);
            result[comp] = _interpolateTrilinearCell(cf, cz0, cz1);
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Runtime material-table lookup.  Material id is a stored scalar channel; the
// pack-owned SSBO at binding 3 supplies the row color.  A missing/invalid id
// leaves the caller's neutral fallback untouched.
// ---------------------------------------------------------------------------
void applyStoredMaterialColor(vec3 gridPos, inout vec3 color) {
    uint materialBase = channelBaseFloats(SEM_MATERIAL_ID);
    if (materialBase == 0xFFFFFFFFu) return;
    float rawId = sampleChannelCategoricalTrilinear(SEM_MATERIAL_ID, gridPos, -1.0);
    if (rawId < 0.0) return;
    // Recipe output channels store MaterialId as the generated evaluator's numeric scalar
    // (for example 5.0 and 8.0), not as an IEEE-754 bit pattern. Decode the categorical
    // value numerically so the pack palette is selected instead of indexing with the float's
    // representation and falling through to undefined/fallback colors.
    uint materialId = uint(max(rawId, 0.0) + 0.5);
    if (materialId == 0u || materialId >= materials.length()) return;
    color = materials[materialId].albedo;
}

// ---------------------------------------------------------------------------
// sampleHitShadingChannels: resolve color (SEM_COLOR, 3 comp) AND roughness
// (SEM_ROUGHNESS, 1 comp) at the SAME hit grid position, sharing ONE brick-
// address resolution across both channels (audit A3: the per-channel entry
// points above each independently resolve brickCoord/flatLookup/brickIdx for
// the identical gridPos; brick addressing depends only on gridPos + bpa, not
// on which channel's data is being read, so the hit-shading call site can
// resolve it once and read all 4 components — color's 3 + roughness's 1 —
// from that single resolved brick).
//
// E15-T1: outEmission (SEM_EMISSION, 1 comp) is a SEPARATE, independent
// sampleChannelScalarTrilinear call, not woven into the shared-brick fast
// path above -- SEM_EMISSION is absent (channelBaseFloats returns
// 0xFFFFFFFFu) on every octree that wasn't baked with
// VIXEN_TIER_OBSERVABLE_STRUCTURE_EMISSIVE, so this is a single cheap
// early-return (missing=0.0) off that path, preserving byte-identical output
// for non-emissive stored bodies without perturbing the color/roughness
// brick-resolution optimization.
// ---------------------------------------------------------------------------
void sampleHitShadingChannels(vec3 gridPos, vec3 missingColor, float missingRoughness,
                              out vec3 outColor, out float outRoughness, out float outEmission) {
    outEmission = sampleChannelScalarTrilinear(SEM_EMISSION, gridPos, 0.0);
    uint colorBase = channelBaseFloats(SEM_COLOR);
    uint roughBase = channelBaseFloats(SEM_ROUGHNESS);
    uint materialBase = channelBaseFloats(SEM_MATERIAL_ID);
    outColor     = missingColor;
    outRoughness = missingRoughness;
    if (colorBase == 0xFFFFFFFFu && roughBase == 0xFFFFFFFFu &&
        materialBase == 0xFFFFFFFFu) return;

    // Resolve the shared brick address ONCE using whichever channel is present
    // (brick addressing itself doesn't depend on `base`); component 0 of that
    // channel comes along for free from the same fetch.
    uint primaryBase = (colorBase != 0xFFFFFFFFu) ? colorBase : roughBase;
    vec3 f; vec4 z0, z1; uint brickIdx; ivec3 local; bool oneBrick;
    _loadTrilinearCellComp(primaryBase, gridPos, 0, g_octreeIdx, f, z0, z1, brickIdx, local, oneBrick);

    if (!oneBrick) {
        // Brick-boundary cell: no shared addressing to reuse — fall back to the
        // independent per-channel resolution (each channel's corners may span
        // different neighbour bricks).
        if (colorBase != 0xFFFFFFFFu) outColor = sampleChannelVec3Trilinear(SEM_COLOR, gridPos, missingColor);
        if (roughBase != 0xFFFFFFFFu) outRoughness = sampleChannelScalarTrilinear(SEM_ROUGHNESS, gridPos, missingRoughness);
        applyStoredMaterialColor(gridPos, outColor);
        return;
    }
    if (brickIdx == 0xFFFFFFFFu) {
        // Unallocated brick: matches the per-corner path's 1e9 sentinel behavior.
        if (colorBase != 0xFFFFFFFFu) outColor = vec3(1e9);
        if (roughBase != 0xFFFFFFFFu) outRoughness = 1e9;
        applyStoredMaterialColor(gridPos, outColor);
        return;
    }

    uint voxel000 = uint(local.z * 64 + local.y * 8 + local.x);
    uint stride    = configs[g_octreeIdx].brickStrideFloats;
    uint poolBrick = configs[g_octreeIdx].poolBrickBase + brickIdx * stride;

    if (colorBase != 0xFFFFFFFFu) {
        vec3 c;
        // Component 0 already loaded above iff colorBase was the primary channel;
        // otherwise (roughness was primary) fetch color's component 0 too.
        if (primaryBase == colorBase) {
            c.x = _interpolateTrilinearCell(f, z0, z1);
        } else {
            uint pb0 = poolBrick + colorBase + voxel000;
            vec4 cz0 = vec4(channelPool[pb0], channelPool[pb0+1u], channelPool[pb0+8u], channelPool[pb0+9u]);
            vec4 cz1 = vec4(channelPool[pb0+64u], channelPool[pb0+65u], channelPool[pb0+72u], channelPool[pb0+73u]);
            c.x = _interpolateTrilinearCell(f, cz0, cz1);
        }
        for (int comp = 1; comp < 3; ++comp) {
            uint pb = poolBrick + colorBase + uint(comp) * VX_VOXELS_PER_BRICK + voxel000;
            vec4 cz0 = vec4(channelPool[pb], channelPool[pb+1u], channelPool[pb+8u], channelPool[pb+9u]);
            vec4 cz1 = vec4(channelPool[pb+64u], channelPool[pb+65u], channelPool[pb+72u], channelPool[pb+73u]);
            c[comp] = _interpolateTrilinearCell(f, cz0, cz1);
        }
        outColor = c;
    }
    if (roughBase != 0xFFFFFFFFu) {
        if (primaryBase == roughBase) {
            outRoughness = _interpolateTrilinearCell(f, z0, z1);
        } else {
            uint pb = poolBrick + roughBase + voxel000;
            vec4 rz0 = vec4(channelPool[pb], channelPool[pb+1u], channelPool[pb+8u], channelPool[pb+9u]);
            vec4 rz1 = vec4(channelPool[pb+64u], channelPool[pb+65u], channelPool[pb+72u], channelPool[pb+73u]);
            outRoughness = _interpolateTrilinearCell(f, rz0, rz1);
        }
    }
    applyStoredMaterialColor(gridPos, outColor);
}

// ---------------------------------------------------------------------------
// sampleSdfTrilinearAtBase: trilinear interpolation of the SDF at a fractional
// grid position, given an ALREADY-RESOLVED channel base (hoisted out of the
// per-step march loop — audit A1's channelBaseFloats(SEM_SDF) linear scan).
// ---------------------------------------------------------------------------
float sampleSdfTrilinearAtBase(vec3 gridPos, int octreeIdx, uint sdfBase) {
    vec3 f;
    vec4 z0, z1;
    _loadTrilinearCell(sdfBase, gridPos, octreeIdx, f, z0, z1);
    return _interpolateTrilinearCell(f, z0, z1);
}

// ---------------------------------------------------------------------------
// sampleSdfTrilinear: trilinear interpolation of the SDF at a fractional grid
// position (in voxel units). gridPos is in octree grid-voxel coordinates
// (0..bpa*8 per axis). Resolves the SEM_SDF channel base itself — callers on
// the hot march-step path should prefer sampleSdfTrilinearAtBase with a
// hoisted base instead.
// ---------------------------------------------------------------------------
float sampleSdfTrilinear(vec3 gridPos, int octreeIdx) {
    return sampleSdfTrilinearAtBase(gridPos, octreeIdx, channelBaseFloats(SEM_SDF));
}

// Same sentinel threshold as marchBrickSdf's SENTINEL_D: a trilinear sample this large means
// the stencil straddled into an unallocated neighbour brick (_samplePoolVoxel -> 1e9), not an
// honest distance.
const float SDF_GRAD_SENTINEL_D = 100.0;

vec3 _normalizeSdfGradient(vec3 g) {
    float len = length(g);
    return (len > 1e-6) ? g / len : vec3(0.0, 1.0, 0.0);
}

// ---------------------------------------------------------------------------
// _sdfGradientFiniteDifference: the ORIGINAL central-difference gradient (6
// extra trilinear samples), kept as the fallback for the rare cell whose own
// 8-corner stencil is sentinel-contaminated (straddles an unallocated
// neighbour brick) -- the analytic cell gradient below has no well-defined
// derivative there, so this preserves the exact old degenerate-cell behavior.
// ---------------------------------------------------------------------------
vec3 _sdfGradientFiniteDifference(vec3 gridPos, int octreeIdx, uint sdfBase) {
    const float h = 0.5;
    float d0 = sampleSdfTrilinearAtBase(gridPos, octreeIdx, sdfBase);

    float dxPlus  = sampleSdfTrilinearAtBase(gridPos + vec3(h,0,0), octreeIdx, sdfBase);
    float dxMinus = sampleSdfTrilinearAtBase(gridPos - vec3(h,0,0), octreeIdx, sdfBase);
    float gx = (abs(dxPlus) > SDF_GRAD_SENTINEL_D) ? (d0 - dxMinus) * 2.0
             : (abs(dxMinus) > SDF_GRAD_SENTINEL_D) ? (dxPlus - d0) * 2.0
             : (dxPlus - dxMinus);

    float dyPlus  = sampleSdfTrilinearAtBase(gridPos + vec3(0,h,0), octreeIdx, sdfBase);
    float dyMinus = sampleSdfTrilinearAtBase(gridPos - vec3(0,h,0), octreeIdx, sdfBase);
    float gy = (abs(dyPlus) > SDF_GRAD_SENTINEL_D) ? (d0 - dyMinus) * 2.0
             : (abs(dyMinus) > SDF_GRAD_SENTINEL_D) ? (dyPlus - d0) * 2.0
             : (dyPlus - dyMinus);

    float dzPlus  = sampleSdfTrilinearAtBase(gridPos + vec3(0,0,h), octreeIdx, sdfBase);
    float dzMinus = sampleSdfTrilinearAtBase(gridPos - vec3(0,0,h), octreeIdx, sdfBase);
    float gz = (abs(dzPlus) > SDF_GRAD_SENTINEL_D) ? (d0 - dzMinus) * 2.0
             : (abs(dzMinus) > SDF_GRAD_SENTINEL_D) ? (dzPlus - d0) * 2.0
             : (dzPlus - dzMinus);

    return _normalizeSdfGradient(vec3(gx, gy, gz));
}

// ---------------------------------------------------------------------------
// _sdfCellGradient: exact analytic gradient of the trilinear interpolant
// represented by the cell's 8 already-loaded corners (z0/z1, see
// _loadTrilinearCell) -- the partial derivatives of
//   mix(mix(mix(z0.x,z0.y,fx),mix(z0.z,z0.w,fx),fy), mix(mix(z1.x,z1.y,fx),mix(z1.z,z1.w,fx),fy), fz)
// w.r.t. fx/fy/fz respectively (audit A2: replaces 7 full trilinear samples,
// including a redundant re-sample of d0, with zero additional pool reads --
// the hit sample already loaded these exact corners).
// ---------------------------------------------------------------------------
vec3 _sdfCellGradient(vec3 f, vec4 z0, vec4 z1) {
    float gx = mix(mix(z0.y - z0.x, z0.w - z0.z, f.y),
                   mix(z1.y - z1.x, z1.w - z1.z, f.y), f.z);
    float gy = mix(mix(z0.z - z0.x, z0.w - z0.y, f.x),
                   mix(z1.z - z1.x, z1.w - z1.y, f.x), f.z);
    float gz = mix(mix(z1.x - z0.x, z1.y - z0.y, f.x),
                   mix(z1.z - z0.z, z1.w - z0.w, f.x), f.y);
    return _normalizeSdfGradient(vec3(gx, gy, gz));
}

bool _sdfCellContaminated(vec4 z0, vec4 z1) {
    return any(greaterThan(abs(z0), vec4(SDF_GRAD_SENTINEL_D))) ||
           any(greaterThan(abs(z1), vec4(SDF_GRAD_SENTINEL_D)));
}

// ---------------------------------------------------------------------------
// sdfGradientStoredFromCell: gradient of the trilinear SDF field at gridPos,
// given the cell (f, z0, z1) the caller ALREADY loaded for the hit sample --
// no extra pool reads on the honest-cell path. Falls back to the original
// sentinel-aware central-difference (_sdfGradientFiniteDifference) exactly
// when any of the 8 corners is sentinel-contaminated, preserving the old
// degenerate-cell (brick-seam) behavior described below.
//
// Sentinel-aware per axis (fallback path only): a central-difference sample straddling a brick
// boundary can read an unallocated neighbour (1e9 sentinel, see _samplePoolVoxel), which would
// otherwise blow up that axis's component and corrupt the normal -- visible as speckled shading
// noise right along brick seams (worst near a smooth-union fillet, where the iso-surface sits
// close to a brick face). marchBrickSdf's own iso-search loop already guards against this
// (SENTINEL_D); the fallback mirrors that guard by falling back to a one-sided difference against
// the known-good on-surface sample (d0, near-zero since gridPos is the just-found hit point)
// whenever a side is contaminated.
// ---------------------------------------------------------------------------
vec3 sdfGradientStoredFromCell(vec3 gridPos, int octreeIdx, vec3 f, vec4 z0, vec4 z1) {
#ifdef VIXEN_SHELL_NORMALS
    vec3 bakedNormal;
    if (sampleShellNormalTrilinear(gridPos, octreeIdx, bakedNormal)) return bakedNormal;
#endif
    return _sdfCellContaminated(z0, z1)
        ? _sdfGradientFiniteDifference(gridPos, octreeIdx, channelBaseFloats(SEM_SDF))
        : _sdfCellGradient(f, z0, z1);
}

// ---------------------------------------------------------------------------
// sdfGradientStored: gradient of the trilinear SDF field at gridPos, re-loading
// the cell itself. Callers that already have the hit cell's (f, z0, z1) on hand
// (the march loop) should use sdfGradientStoredFromCell instead to avoid the
// redundant reload.
// ---------------------------------------------------------------------------
vec3 sdfGradientStored(vec3 gridPos, int octreeIdx) {
    uint sdfBase = channelBaseFloats(SEM_SDF);
    vec3 f;
    vec4 z0, z1;
    _loadTrilinearCell(sdfBase, gridPos, octreeIdx, f, z0, z1);
    return sdfGradientStoredFromCell(gridPos, octreeIdx, f, z0, z1);
}
#endif
