using Yeroket.Util.KernelFramework;

namespace Vixen.Codegen.Gpu;

// GB1 (R857.4/R857.5): the schema-owned records shared by the generated tile
// candidate systems and their native render-graph resource nodes.
//
// A world row per parent, followed by calls in parent and source order. The
// world prefix is also the input to LOD and the full-domain range hierarchy.
// A positive half extent certifies a box. Otherwise use the parent sphere.
[GpuStruct(Layout = GpuLayout.Std430)]
public struct InstanceBound
{
    public float centerX;
    public float centerY;
    public float centerZ;
    public float radius;
    public float halfX; public float halfY; public float halfZ;
    public int parent;
}

[GpuStruct(Layout = GpuLayout.Std430)]
public struct TileBinView
{
    public float viewXx; public float viewXy; public float viewXz; public float viewXw;
    public float viewYx; public float viewYy; public float viewYz; public float viewYw;
    public float viewZx; public float viewZy; public float viewZz; public float viewZw;
    public float focalX; public float focalY; public float centerX; public float centerY;
    public float nearPlane; public float tileSize;
    public int tilesX; public int tilesY;
    // Rank pages coarsen when all calls cannot have their own bit.
    // Members of an occupied page are tested against their exact rectangles.
    public int wordCapacity;
    public int pageSize;
    public int callCount;
    public int instanceCount;
    // Inverse projection z/w columns and the consumer's depth convention.
    public float projectionZX; public float projectionZY; public float projectionZZ; public float projectionZW;
    public float depthEncodingX; public float depthEncodingY; public float depthEncodingZ; public float depthEncodingW;
}

// One word of a tile's rank set. Word-major: word w of tile t is entry w * tileCount + t, so a
// pass over tiles touches consecutive words.
[GpuStruct(Layout = GpuLayout.Std430)]
public struct TileRankWord
{
    public uint bits;
}

// Indexed by rank. Instance addresses the parent stream, source identifies
// the projected expression. All calls of a parent form a contiguous range.
[GpuStruct(Layout = GpuLayout.Std430)]
public struct InstanceOrder
{
    public uint instance;
    public uint source;
    public float depth;
    public int minX; public int minY; public int maxX; public int maxY;
    public int cull;
    public float centerX; public float centerY; public float centerZ;
    public float halfX; public float halfY; public float halfZ;
}

[GpuStruct(Layout = GpuLayout.Std430)]
public struct TileBinStats
{
    public uint listed;
    public uint behindCamera;
    public uint offScreen;
    public uint overflowed;
}

[GpuStruct(Layout = GpuLayout.Std430)]
public struct TileRect
{
    public int minX; public int minY; public int maxX; public int maxY;
    public float nearDepth; public int cull;

    public TileRect(int minX, int minY, int maxX, int maxY, float nearDepth, int cull)
    {
        this.minX = minX; this.minY = minY; this.maxX = maxX; this.maxY = maxY;
        this.nearDepth = nearDepth; this.cull = cull;
    }
}
