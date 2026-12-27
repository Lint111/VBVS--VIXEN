// GB1 (R857.4/R857.5): generated camera-ray tile candidate sets, z-bin form (fable-research1 B-A).
// One pass ranks the instances front to back (near depth, then instance id) and clears the tile
// rank sets; the scatter sets one bit per (instance, tile) at the instance's rank. The march visits a tile's set bits in rank order, so it sees the
// candidates in the same order a per-tile sort by (near depth, instance) produced, without one.
using System;
using System.Threading;
using Undertow.Modding.Schema;
using Vixen.Lod;
using Undertow.Sim.Systems;
using Yeroket.Util.KernelFramework;

namespace Vixen.Codegen.Gpu;

public static class TileBinOps
{
    public const int CullNone = 0;
    public const int CullBehindCamera = 1;
    public const int CullOffScreen = 2;
    public const int RankBits = 32;

    [KernelCallable]
    public static TileRect ProjectBound(float centerX, float centerY, float centerZ, float radius, TileBinView view)
    {
        float vx = view.viewXx * centerX + view.viewXy * centerY + view.viewXz * centerZ + view.viewXw;
        float vy = view.viewYx * centerX + view.viewYy * centerY + view.viewYz * centerZ + view.viewYw;
        float vz = view.viewZx * centerX + view.viewZy * centerY + view.viewZz * centerZ + view.viewZw;
        float nearDepth = vz - radius;
        float farDepth = vz + radius;
        int lastX = view.tilesX - 1;
        int lastY = view.tilesY - 1;
        if (farDepth <= view.nearPlane) return new TileRect(0, 0, -1, -1, 0.0f, CullBehindCamera);
        if (nearDepth <= view.nearPlane) return new TileRect(0, 0, lastX, lastY, view.nearPlane, CullNone);
        float left = vx - radius;
        float right = vx + radius;
        float bottom = vy - radius;
        float top = vy + radius;
        float leftDepth = left < 0.0f ? nearDepth : farDepth;
        float rightDepth = right > 0.0f ? nearDepth : farDepth;
        float bottomDepth = bottom < 0.0f ? nearDepth : farDepth;
        float topDepth = top > 0.0f ? nearDepth : farDepth;
        float minPixelX = view.centerX + view.focalX * (left / leftDepth) - 0.5f;
        float maxPixelX = view.centerX + view.focalX * (right / rightDepth) + 0.5f;
        float minPixelY = view.centerY + view.focalY * (bottom / bottomDepth) - 0.5f;
        float maxPixelY = view.centerY + view.focalY * (top / topDepth) + 0.5f;
        float width = view.tileSize * (float)view.tilesX;
        float height = view.tileSize * (float)view.tilesY;
        if (maxPixelX < 0.0f || maxPixelY < 0.0f || minPixelX >= width || minPixelY >= height)
            return new TileRect(0, 0, -1, -1, nearDepth, CullOffScreen);
        int minX = Math.Max((int)Math.Floor(minPixelX / view.tileSize), 0);
        int minY = Math.Max((int)Math.Floor(minPixelY / view.tileSize), 0);
        int maxX = Math.Min((int)Math.Floor(maxPixelX / view.tileSize), lastX);
        int maxY = Math.Min((int)Math.Floor(maxPixelY / view.tileSize), lastY);
        return new TileRect(minX, minY, maxX, maxY, nearDepth, CullNone);
    }

    // The rank key: ProjectBound's near depth (the near plane for a bound that crosses it).
    // A bound behind the camera is never binned; it ranks last.
    [KernelCallable]
    public static float RankDepth(float centerX, float centerY, float centerZ, float radius, TileBinView view)
    {
        float vz = view.viewZx * centerX + view.viewZy * centerY + view.viewZz * centerZ + view.viewZw;
        float nearDepth = vz - radius;
        if (vz + radius <= view.nearPlane) return 3.402823e38f;
        return nearDepth <= view.nearPlane ? view.nearPlane : nearDepth;
    }

    // RL0 (R860): the LOD footprint q of a bound, SVO ComputeLodQ's measure: the world size of one
    // pixel at the bound's nearest distance from the camera (centre distance minus radius, never
    // negative) over the bound's diameter. It grows with distance; a zero radius selects the finest
    // band. The distance is euclidean, so an instance beside or behind the camera keeps the band
    // its distance gives (its shadows and GI read the same band).
    [KernelCallable]
    public static float LodQ(float centerX, float centerY, float centerZ, float radius, TileBinView view)
    {
        if (radius <= 0.0f) return 0.0f;
        float vx = view.viewXx * centerX + view.viewXy * centerY + view.viewXz * centerZ + view.viewXw;
        float vy = view.viewYx * centerX + view.viewYy * centerY + view.viewYz * centerZ + view.viewYw;
        float vz = view.viewZx * centerX + view.viewZy * centerY + view.viewZz * centerZ + view.viewZw;
        float distance = (float)Math.Sqrt(vx * vx + vy * vy + vz * vz) - radius;
        if (distance <= 0.0f) return 0.0f;
        return distance / (2.0f * radius * view.focalY);
    }

    [KernelCallable]
    public static bool CandidateBefore(float depth, uint instance, float otherDepth, uint otherInstance)
        => depth < otherDepth || (depth == otherDepth && instance < otherInstance);

    // Scatter invocations per instance (R857.3): up to four 8x8 workgroups' worth, fewer when
    // the view-depth dispatch cannot hold instanceCount of them. The dispatch has at least
    // (tilesX - 1) * (tilesY - 1) * TilePixels invocations, since a tile is 8x8 pixels.
    public const int ScatterLaneCount = 256;
    public const int TilePixels = 64;

    [KernelCallable]
    public static int ScatterLanes(TileBinView view)
    {
        int available = (view.tilesX - 1) * (view.tilesY - 1) * TilePixels;
        if (view.instanceCount <= 0) return ScatterLaneCount;
        int lanes = available / view.instanceCount;
        if (lanes > ScatterLaneCount) return ScatterLaneCount;
        return lanes < 1 ? 1 : lanes;
    }

    // Invocations of a view-depth-extent pass that are certain to exist (see ScatterLanes).
    [KernelCallable]
    public static int GuaranteedInvocations(TileBinView view)
    {
        int available = (view.tilesX - 1) * (view.tilesY - 1) * TilePixels;
        return available < 1 ? 1 : available;
    }

    // Rank words in use per tile this frame.
    [KernelCallable]
    public static int TileWords(TileBinView view)
    {
        int words = (view.instanceCount + RankBits - 1) / RankBits;
        return words < view.wordCapacity ? words : view.wordCapacity;
    }
}

public static class TileBinningPhases
{
    [DispatchScope("core:tile-bin-prepare", Trigger = DispatchTrigger.EveryTick)]
    public static class Prepare { }

    [DispatchScope("core:tile-bin-scatter", Trigger = DispatchTrigger.EveryTick)]
    [AfterSystem(typeof(Prepare))]
    public static class Scatter { }
}

[KernelSystem]
[InGroup(typeof(TileBinningPhases.Prepare))]
public static class TileBinPrepareSystem
{
    // Rows of RecipeLodBand per ladder slot (LodSelection.h kMaxLodBands).
    public const int LodBandsPerRecipe = 4;
    // A band row's variantRecipeId when the band marches the instance's own recipe.
    public const uint SelfRecipe = 0xFFFFFFFFu;

    [GaiaQuery]
    public static QuerySpec Instances() => Gaia.Query()
        .All<InstanceBound>()
        .All<FrameTargetsRef, R32f>(row => row.ViewDepth);

    [Update]
    public static void Run(in InstanceBound[] bounds, in TileBinView[] view,
        in Texture2D<R32f> viewDepth, in InstanceRecipe[] recipes, in RecipeLodBand[] lodBands,
        ref InstanceOrder[] order, ref TileRankWord[] words, ref InstanceBand[] bands, int i)
    {
        // Clear this frame's tile rank sets, word-parallel across the dispatch.
        int clearLanes = TileBinOps.GuaranteedInvocations(view[0]);
        int wordCount = view[0].tilesX * view[0].tilesY * TileBinOps.TileWords(view[0]);
        if (i < clearLanes)
        {
            for (int word = i; word < wordCount; word += clearLanes) words[word].bits = 0u;
        }
        if (i >= view[0].instanceCount) return;
        // RL0 (R860): the instance's LOD band, before the rank's capacity check so every instance
        // gets one. Stateless: q from this frame's bound only, no history (R860.2). The rows are
        // read through `instance`, not the dispatch index: the emitter hoists an `[i]` row read
        // (and a plain alias of i) into main() for every invocation of the view-depth extent,
        // past the end of the instance rows. i < instanceCount here, so the remainder is i.
        int instance = i % view[0].instanceCount;
        float q = TileBinOps.LodQ(bounds[instance].centerX, bounds[instance].centerY,
            bounds[instance].centerZ, bounds[instance].radius, view[0]);
        int bandRow = (int)recipes[instance].lodSlot * LodBandsPerRecipe;
        uint band = LodBandCallables.SelectLodBand(q, lodBands[bandRow].maxQ, lodBands[bandRow + 1].maxQ,
            lodBands[bandRow + 2].maxQ, (uint)LodBandsPerRecipe);
        uint variant = lodBands[bandRow + (int)band].variantRecipeId;
        bands[instance].band = band;
        bands[instance].variantRecipeId = variant == SelfRecipe ? recipes[instance].recipeId : variant;
        // GB3. One independent range per lane. Prefix rows hold 4-body
        // leaves, then 64-body parents. Both levels read the same immutable
        // inputs. No atomics, inter-workgroup dependency or camera rejection.
        // Inverted intervals force visits. An incomplete launch also marks
        // row zero with a distinct inverted interval for a complete walk.
        int count = view[0].instanceCount;
        // A small stream fits one terminal range in row zero.
        int leaves = count < 32 ? 0 : 1 + (count - 1) / 4;
        int parents = 1 + (count - 1) / 64;
        float lowX = 3.402823e38f;
        float lowY = lowX;
        float lowZ = lowX;
        float highX = -lowX;
        float highY = highX;
        float highZ = highX;
        bool valid = count <= clearLanes && instance < leaves + parents;
        if (valid)
        {
            int span = instance < leaves ? 4 : 64;
            int first = instance < leaves ? instance * 4 : (instance - leaves) * 64;
            int end = first + Math.Min(span, count - first);
            for (int j = first; j < end; j++)
            {
                float r = bounds[j].radius;
                float x = bounds[j].centerX;
                float y = bounds[j].centerY;
                float z = bounds[j].centerZ;
                if (recipes[j].shadowCullable == 0u || !(r > 0.0f && r < 1.0e15f &&
                    Math.Abs(x) < 1.0e15f && Math.Abs(y) < 1.0e15f && Math.Abs(z) < 1.0e15f))
                    valid = false;
                lowX = Math.Min(lowX, x - r);
                lowY = Math.Min(lowY, y - r);
                lowZ = Math.Min(lowZ, z - r);
                highX = Math.Max(highX, x + r);
                highY = Math.Max(highY, y + r);
                highZ = Math.Max(highZ, z + r);
            }
        }
        bands[instance].shadowMinX = valid ? lowX : (count > clearLanes ? 2.0f : 1.0f);
        bands[instance].shadowMinY = valid ? lowY : 1.0f;
        bands[instance].shadowMinZ = valid ? lowZ : 1.0f;
        bands[instance].shadowMaxX = valid ? highX : -1.0f;
        bands[instance].shadowMaxY = valid ? highY : -1.0f;
        bands[instance].shadowMaxZ = valid ? highZ : -1.0f;
        // More instances than the rank words hold: nothing is ranked (the order buffer holds
        // wordCapacity * 32 entries) and the march falls back for every tile (R861.1).
        if (view[0].instanceCount > view[0].wordCapacity * TileBinOps.RankBits) return;
        // The query binds ViewDepth for the dispatch extent; the generator refuses a texture view
        // that is never read (YK_KF_4020), so read one texel (no history value is below -FLT_MAX).
        if (viewDepth.Previous[0].x < -3.402823e38f) return;
        // Rank = number of instances ordered before this one. Every invocation counts over the
        // same keys, so the ranks are a permutation and need no sort.
        float depth = TileBinOps.RankDepth(bounds[i].centerX, bounds[i].centerY, bounds[i].centerZ,
            bounds[i].radius, view[0]);
        int rank = 0;
        for (int other = 0; other < view[0].instanceCount; other++)
        {
            float otherDepth = TileBinOps.RankDepth(bounds[other].centerX, bounds[other].centerY,
                bounds[other].centerZ, bounds[other].radius, view[0]);
            if (TileBinOps.CandidateBefore(otherDepth, (uint)other, depth, (uint)i)) rank++;
        }
        order[rank].instance = (uint)i;
        order[rank].depth = depth;
        order[i].rank = (uint)rank;
    }
}

[KernelSystem]
[InGroup(typeof(TileBinningPhases.Scatter))]
public static class TileBinScatterSystem
{
    [GaiaQuery]
    public static QuerySpec Instances() => Gaia.Query()
        .All<InstanceBound>()
        .All<FrameTargetsRef, R32f>(row => row.ViewDepth);

    [Update]
    public static void Run(in InstanceBound[] bounds, in TileBinView[] view,
        in Texture2D<R32f> viewDepth, in InstanceOrder[] order, ref TileRankWord[] words,
        ref TileBinStats[] stats, int i)
    {
        // Every instance gets ScatterLanes invocations that walk its tile rectangle in
        // stride (R857.3 binning budget); each sets the instance's rank bit in every tile it
        // covers. The bit's position, not the write order, carries the front-to-back order.
        // The lane count is computed before the bound check: a callable inside the leading
        // guard is hoisted into main() with its block argument unindexed (generator gap).
        int lanes = TileBinOps.ScatterLanes(view[0]);
        if (i >= view[0].instanceCount * lanes) return;
        // The query binds ViewDepth for the dispatch extent; read one texel (see TileBinPrepareSystem).
        if (viewDepth.Previous[0].x < -3.402823e38f) return;
        int instance = i / lanes;
        int lane = i - instance * lanes;
        TileRect rect = TileBinOps.ProjectBound(bounds[instance].centerX, bounds[instance].centerY,
            bounds[instance].centerZ, bounds[instance].radius, view[0]);
        if (rect.cull == TileBinOps.CullBehindCamera)
        {
            if (lane == 0) Interlocked.Increment(ref stats[0].behindCamera);
            return;
        }
        if (rect.cull == TileBinOps.CullOffScreen)
        {
            if (lane == 0) Interlocked.Increment(ref stats[0].offScreen);
            return;
        }
        if (view[0].instanceCount > view[0].wordCapacity * TileBinOps.RankBits)
        {
            if (lane == 0) Interlocked.Increment(ref stats[0].overflowed);
            return;
        }
        uint rank = order[instance].rank;
        int rankWord = (int)(rank / 32u);
        if (rankWord >= TileBinOps.TileWords(view[0]))
        {
            if (lane == 0) Interlocked.Increment(ref stats[0].overflowed);
            return;
        }
        uint rankBit = 1u << (int)(rank % 32u);
        int tileCount = view[0].tilesX * view[0].tilesY;
        int wordBase = rankWord * tileCount;
        int width = rect.maxX - rect.minX + 1;
        int area = width * (rect.maxY - rect.minY + 1);
        // No occlusion test here: last frame's depth belongs to last frame's camera, and the Hi-Z cull
        // (InstanceOcclusionCull.comp) removes hidden stored bodies with that camera.
        uint listed = 0u;
        for (int offset = lane; offset < area; offset += lanes)
        {
            int row = offset / width;
            int tileY = rect.minY + row;
            int tileX = rect.minX + (offset - row * width);
            int tile = tileY * view[0].tilesX + tileX;
            listed++;
            Interlocked.Or(ref words[wordBase + tile].bits, rankBit);
        }
        if (listed > 0u) Interlocked.Add(ref stats[0].listed, listed);
    }
}
