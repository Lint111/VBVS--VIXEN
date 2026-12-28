// Counted camera calls. World order remains independent of the camera.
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

    // A subpixel parent is itself the far hit. Keep that representation
    // whenever the diameter could fit a pixel anywhere along the interval.
    // 1/focalY bounds the pinhole angular coefficient from above.
    [KernelCallable]
    public static bool ParentProxy(InstanceBound parent, TileBinView view)
    {
        float x = view.viewXx * parent.centerX + view.viewXy * parent.centerY + view.viewXz * parent.centerZ + view.viewXw;
        float y = view.viewYx * parent.centerX + view.viewYy * parent.centerY + view.viewYz * parent.centerZ + view.viewYw;
        float z = view.viewZx * parent.centerX + view.viewZy * parent.centerY + view.viewZz * parent.centerZ + view.viewZw;
        float limit = parent.radius * (2.0f * view.focalY - 1.0f);
        return limit <= 0.0f || x*x + y*y + z*z >= limit*limit * 0.9999f;
    }

    [KernelCallable]
    public static float Reach(float x, float y, float z, InstanceBound bound)
    {
        if (bound.halfX <= 0.0f) return bound.radius;
        return Math.Abs(x) * bound.halfX + Math.Abs(y) * bound.halfY + Math.Abs(z) * bound.halfZ;
    }

    [KernelCallable]
    public static TileRect ProjectBound(InstanceBound bound, TileBinView view)
    {
        float vx = view.viewXx * bound.centerX + view.viewXy * bound.centerY + view.viewXz * bound.centerZ + view.viewXw;
        float vy = view.viewYx * bound.centerX + view.viewYy * bound.centerY + view.viewYz * bound.centerZ + view.viewYw;
        float vz = view.viewZx * bound.centerX + view.viewZy * bound.centerY + view.viewZz * bound.centerZ + view.viewZw;
        float rx = Reach(view.viewXx, view.viewXy, view.viewXz, bound);
        float ry = Reach(view.viewYx, view.viewYy, view.viewYz, bound);
        float rz = Reach(view.viewZx, view.viewZy, view.viewZz, bound);
        float nearDepth = vz - rz;
        float farDepth = vz + rz;
        int lastX = view.tilesX - 1;
        int lastY = view.tilesY - 1;
        if (farDepth < 0.0f) return new TileRect(0, 0, -1, -1, 0.0f, CullBehindCamera);
        if (nearDepth <= view.nearPlane) return new TileRect(0, 0, lastX, lastY, 0.0f, CullNone);
        float left = vx - rx;
        float right = vx + rx;
        float bottom = vy - ry;
        float top = vy + ry;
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
        int minX = (int)Math.Floor(Math.Max(minPixelX, 0.0f) / view.tileSize);
        int minY = (int)Math.Floor(Math.Max(minPixelY, 0.0f) / view.tileSize);
        int maxX = Math.Min((int)Math.Floor(Math.Min(maxPixelX, width) / view.tileSize), lastX);
        int maxY = Math.Min((int)Math.Floor(Math.Min(maxPixelY, height) / view.tileSize), lastY);
        return new TileRect(minX, minY, maxX, maxY, nearDepth, CullNone);
    }

    // March begins at the eye. A straddler has lower bound zero, even
    // when the exit lies between the eye and the projection near plane.
    [KernelCallable]
    public static float RankDepth(InstanceBound bound, TileBinView view)
    {
        float vz = view.viewZx * bound.centerX + view.viewZy * bound.centerY + view.viewZz * bound.centerZ + view.viewZw;
        float r = Reach(view.viewZx, view.viewZy, view.viewZz, bound);
        if (vz + r < 0.0f) return 3.402823e38f;
        return vz - r <= view.nearPlane ? 0.0f : vz - r;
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

    // Scatter invocations per call (R857.3): up to four 8x8 workgroups' worth, fewer when
    // the view-depth dispatch cannot hold callCount of them. The dispatch has at least
    // (tilesX - 1) * (tilesY - 1) * TilePixels invocations, since a tile is 8x8 pixels.
    public const int ScatterLaneCount = 256;
    public const int TilePixels = 64;

    [KernelCallable]
    public static int ScatterLanes(TileBinView view)
    {
        int available = (view.tilesX - 1) * (view.tilesY - 1) * TilePixels;
        if (view.callCount <= 0) return ScatterLaneCount;
        int lanes = available / view.callCount;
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

    // Leaves, one summary per 32 leaves and a root word. Word-major.
    [KernelCallable]
    public static int TileWords(TileBinView view)
    {
        if (view.callCount == 0) return 0;
        return 1 + (view.callCount - 1) / view.pageSize / RankBits;
    }

    [KernelCallable]
    public static int SlabWords(TileBinView view)
    {
        int leaves = TileWords(view);
        return leaves + (leaves + 31) / 32 + 1;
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
        int wordCount = view[0].tilesX * view[0].tilesY * TileBinOps.SlabWords(view[0]);
        if (i < clearLanes)
        {
            for (int word = i; word < wordCount; word += clearLanes) words[word].bits = 0u;
        }
        if (i >= view[0].callCount) return;
        // The counted launch is capped at the pixel extent. Stride even on
        // a one-pixel view so every parent and every call gets one owner.
        if (viewDepth.Previous[0].x < -3.402823e38f) return;
        if (i >= clearLanes) return;
        for (int instance = i; instance < view[0].instanceCount; instance += clearLanes)
        {
            float q = TileBinOps.LodQ(bounds[instance].centerX, bounds[instance].centerY,
                bounds[instance].centerZ, bounds[instance].radius, view[0]);
            int bandRow = (int)recipes[instance].lodSlot * LodBandsPerRecipe;
            uint band = LodBandCallables.SelectLodBand(q, lodBands[bandRow].maxQ, lodBands[bandRow + 1].maxQ,
                lodBands[bandRow + 2].maxQ, (uint)LodBandsPerRecipe);
            uint variant = lodBands[bandRow + (int)band].variantRecipeId;
            bands[instance].band = band;
            bands[instance].centerX = bounds[instance].centerX;
            bands[instance].centerY = bounds[instance].centerY;
            bands[instance].centerZ = bounds[instance].centerZ;
            bands[instance].radius = recipes[instance].shadowRadius;
            bands[instance].variantRecipeId = variant == SelfRecipe ? recipes[instance].recipeId : variant;
            // GB3. One independent range per lane. Prefix rows hold 4-body
            // leaves, then 64-body parents. Both levels read the same immutable
            // inputs. No atomics, inter-workgroup dependency or camera rejection.
            // Inverted intervals force visits.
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
            bool valid = instance < leaves + parents;
            if (valid)
            {
                int span = instance < leaves ? 4 : 64;
                int first = instance < leaves ? instance * 4 : (instance - leaves) * 64;
                int end = first + Math.Min(span, count - first);
                for (int j = first; j < end; j++)
                {
                    float r = recipes[j].shadowRadius;
                    float x = bounds[j].centerX;
                    float y = bounds[j].centerY;
                    float z = bounds[j].centerZ;
                    if (!(r > 0.0f && r < 1.0e15f &&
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
            bands[instance].shadowMinX = valid ? lowX : 1.0f;
            bands[instance].shadowMinY = valid ? lowY : 1.0f;
            bands[instance].shadowMinZ = valid ? lowZ : 1.0f;
            bands[instance].shadowMaxX = valid ? highX : -1.0f;
            bands[instance].shadowMaxY = valid ? highY : -1.0f;
            bands[instance].shadowMaxZ = valid ? highZ : -1.0f;
        }
        for (int source = i; source < view[0].callCount; source += clearLanes)
        {
            int index = view[0].instanceCount + source;
            int parent = bounds[index].parent;
            bool proxy = bounds[index].halfX > 0.0f && TileBinOps.ParentProxy(bounds[parent], view[0]);
            int selected = proxy ? parent : index;
            TileRect rect = TileBinOps.ProjectBound(bounds[selected], view[0]);
            // The parent march starts on its sphere. Its upper endpoint is
            // clipped by the running winner, which also limits refinement.
            // Preserve that interval order across parents. Within one parent
            // order independent calls by their tighter depths, then source.
            float depth = TileBinOps.RankDepth(bounds[parent], view[0]);
            float callDepth = TileBinOps.RankDepth(bounds[index], view[0]);
            int rank = 0;
            for (int other = 0; other < view[0].callCount; other++)
            {
                int row = view[0].instanceCount + other;
                int owner = bounds[row].parent;
                if (owner == parent)
                {
                    float siblingDepth = TileBinOps.RankDepth(bounds[row], view[0]);
                    if (TileBinOps.CandidateBefore(siblingDepth, (uint)other, callDepth, (uint)source)) rank++;
                }
                else
                {
                    float otherDepth = TileBinOps.RankDepth(bounds[owner], view[0]);
                    if (TileBinOps.CandidateBefore(otherDepth, (uint)owner, depth, (uint)parent)) rank++;
                }
            }
            order[rank].source = (uint)source;
            order[rank].instance = (uint)parent;
            order[rank].depth = depth;
            order[rank].minX = rect.minX;
            order[rank].minY = rect.minY;
            order[rank].maxX = rect.maxX;
            order[rank].maxY = rect.maxY;
            bool duplicate = proxy && source > 0 && bounds[index - 1].parent == parent;
            order[rank].cull = duplicate ? TileBinOps.CullOffScreen : rect.cull;
            order[rank].centerX = bounds[selected].centerX;
            order[rank].centerY = bounds[selected].centerY;
            order[rank].centerZ = bounds[selected].centerZ;
            order[rank].halfX = bounds[selected].halfX;
            order[rank].halfY = bounds[selected].halfY;
            order[rank].halfZ = bounds[selected].halfZ;
        }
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
        int lanes = TileBinOps.ScatterLanes(view[0]);
        if (i >= view[0].callCount * lanes) return;
        if (viewDepth.Previous[0].x < -3.402823e38f) return;
        int stride = TileBinOps.GuaranteedInvocations(view[0]);
        if (i >= stride) return;
        int leaves = TileBinOps.TileWords(view[0]);
        int root = leaves + (leaves + 31) / 32;
        int tileCount = view[0].tilesX * view[0].tilesY;
        uint listed = 0u;
        for (int work = i; work < view[0].callCount * lanes; work += stride)
        {
            int rank = work / lanes;
            int lane = work - rank * lanes;
            if (order[rank].cull != TileBinOps.CullNone)
            {
                if (lane == 0)
                {
                    if (order[rank].cull == TileBinOps.CullBehindCamera) Interlocked.Increment(ref stats[0].behindCamera);
                    else Interlocked.Increment(ref stats[0].offScreen);
                }
                continue;
            }
            int page = rank / view[0].pageSize;
            int leaf = page / 32;
            int summary = leaf / 32;
            int width = order[rank].maxX - order[rank].minX + 1;
            int area = width * (order[rank].maxY - order[rank].minY + 1);
            for (int offset = lane; offset < area; offset += lanes)
            {
                int row = offset / width;
                int tile = (order[rank].minY + row) * view[0].tilesX + order[rank].minX + (offset - row * width);
                listed++;
                Interlocked.Or(ref words[leaf * tileCount + tile].bits, 1u << (page % 32));
                Interlocked.Or(ref words[(leaves + summary) * tileCount + tile].bits, 1u << (leaf % 32));
                Interlocked.Or(ref words[root * tileCount + tile].bits, 1u << summary);
            }
        }
        if (listed > 0u) Interlocked.Add(ref stats[0].listed, listed);
    }
}
