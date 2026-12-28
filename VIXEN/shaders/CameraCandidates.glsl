uint readRankWord(int index) {
#ifdef VIXEN_TEST_VISIBILITY_WORK
    ++rankReads;
#endif
    return tileRankWords[index].bits;
}

// A summary bit names a nonempty word. A leaf bit names a contiguous
// rank page. Exhaust the exact page before descending to the next bit.
struct TileCursor {
    int tile, stride, leaves, summary, leaf, nextRank, endRank;
    uint rootBits, summaryBits, leafBits, lastParent;
};

TileCursor cameraCursor(TileBinView view, ivec2 tile) {
    int leaves = view.callCount == 0 ? 0 : 1 + (view.callCount - 1) / view.pageSize / 32;
    int root = leaves + (leaves + 31) / 32;
    int stride = view.tilesX * view.tilesY;
    int address = tile.x + tile.y * view.tilesX;
    // Start at the first level with more than one possible child. A
    // one-word tile needs neither of its two redundant directory reads.
    TileCursor c = TileCursor(address, stride, leaves, 0, 0, 0, 0, 0u, 0u, 0u, 0xffffffffu);
    if (leaves == 1) c.leafBits = readRankWord(address);
    else if (leaves <= 32) c.summaryBits = readRankWord(leaves * stride + address);
    else c.rootBits = readRankWord(root * stride + address);
    return c;
}

int popRankBit(inout uint bits) {
    int bit = findLSB(bits);
    bits &= bits - 1u;
    return bit;
}

int nextCameraRank(inout TileCursor c, TileBinView view) {
    if (c.nextRank == c.endRank) {
        if (c.leafBits == 0u) {
            if (c.summaryBits == 0u) {
                if (c.rootBits == 0u) return -1;
                c.summary = popRankBit(c.rootBits);
                c.summaryBits = readRankWord((c.leaves + c.summary) * c.stride + c.tile);
            }
            c.leaf = 32 * c.summary + popRankBit(c.summaryBits);
            c.leafBits = readRankWord(c.leaf * c.stride + c.tile);
        }
        int page = 32 * c.leaf + popRankBit(c.leafBits);
        if (view.pageSize == 1) return page;
        c.nextRank = page * view.pageSize;
        c.endRank = c.nextRank + min(view.pageSize, view.callCount - c.nextRank);
    }
    return c.nextRank++;
}

bool admitsCameraRay(InstanceOrder call, ivec2 tile, vec3 origin, vec3 dir) {
    if (call.cull != 0 || tile.x < call.minX || tile.y < call.minY ||
        tile.x > call.maxX || tile.y > call.maxY) return false;
    if (call.halfX <= 0.0) return true;
    vec3 delta = vec3(call.centerX, call.centerY, call.centerZ) - origin;
    vec3 extent = vec3(call.halfX, call.halfY, call.halfZ) + 0.00001 * abs(delta);
    float enter = 0.0;
    float leave = 3.402823e38;
    for (int axis = 0; axis < 3; ++axis) {
        if (dir[axis] == 0.0) {
            if (abs(delta[axis]) > extent[axis]) return false;
        } else {
            float a = (delta[axis] - extent[axis]) / dir[axis];
            float b = (delta[axis] + extent[axis]) / dir[axis];
            enter = max(enter, min(a, b));
            leave = min(leave, max(a, b));
        }
    }
    return enter <= leave;
}

// Parent runs are contiguous even across page boundaries. The first
// intersecting sibling owns the original march and its single contribution.
bool ownsCameraRay(inout TileCursor cursor, InstanceOrder call, ivec2 tile, vec3 origin, vec3 dir) {
    if (call.instance == cursor.lastParent || !admitsCameraRay(call, tile, origin, dir)) return false;
    cursor.lastParent = call.instance;
    return true;
}
