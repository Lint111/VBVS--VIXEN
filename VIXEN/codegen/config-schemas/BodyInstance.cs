using Yeroket.Util.KernelFramework;

namespace Vixen.Gpu;

// One entry of the existing instance ring. The tile's instance index addresses
// this same row for primary, secondary and light queries, including off-screen bodies.
[GpuStruct]
public struct BodyInstance
{
    [GpuArray(3)] public float color;
    public uint octreeIndex;
    public uint providerKind;
    public uint recipeId;
    // Absolute word offsets in the same fenced frame as the compiled operands.
    public uint parameterStart;
    public float emission;
    public uint recipeFrame;
    public uint previousParameterStart;
    public Float3 recipeBoundCenter;
    // Zero selects the conservative bound for the whole parameter domain.
    public float recipeBoundRadius;
}
