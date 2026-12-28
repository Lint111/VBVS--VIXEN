using Yeroket.Util.KernelFramework;

namespace Vixen.Gpu;

// Canonical EmitterSample — one source for C++ (Vixen::Gpu) + GLSL.
// Count-agnostic lighting (R502, lightdesign §2.1): the one explicit emitter sample that
// sampleEmitter() returns and the S1 reservoir stores. 48 B std430: vec3 + scalar share a 16 B
// slot, and the instance index opens a third slot with 12 B of padding.
//
//   position -- world-space point on the emitter surface.
//   key      -- pipeline(2b) | low 8 bits of the instance | origin id; identifies the sample.
//   radiance -- colour x intensity (W sr^-1 m^-2) at the sample.
//   pdf      -- density w.r.t. area over ALL emitters (pipeline mixture already folded in).
//   instanceIdx -- body instance the sample lies on; the normal is re-derived from it, not stored.
[GpuStruct]
public struct EmitterSample
{
    public Float3 position; // @0
    public uint key;        // @12
    public Float3 radiance; // @16
    public float pdf;       // @28
    public uint instanceIdx; // @32
}
