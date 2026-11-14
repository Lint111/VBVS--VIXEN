using Undertow.Sim.Systems;
using Yeroket.Util.KernelFramework;

namespace Vixen.Codegen.Gpu;

// Channel kinds are supplied by the kernel vocabulary. These local carriers keep
// the declaration closure available to the consumer-side Roslyn compilation; the
// channel facets, not fields on these marker types, own the ABI and image format.
public struct Camera { }
public struct Color { }
public struct Normal { }
public struct Roughness { }
public struct Metallic { }
public struct Emission { }
public struct Material { }
public struct CelProfile { }
public struct LightSet { }
public struct ShadedRadiance { }

[KernelSystem("core:shade-unlit", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in unlit shading parity")]
public static class ShadeUnlitSystem
{
    [Update]
    public static void Run(in Color color, in Emission emission, in Material material,
                           ref ShadedRadiance radiance) { }
}

[KernelSystem("core:shade-cel", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in cel shading parity")]
public static class ShadeCelSystem
{
    [Update]
    public static void Run(in Color color, in Normal normal, in Roughness roughness,
                           in Material material, in CelProfile profile,
                           ref ShadedRadiance radiance) { }
}

[KernelSystem("core:shade-lambert-ggx", Emit = KernelEmitTargets.Glsl)]
[Relaxed("visual-only built-in Lambert plus GGX shading parity")]
public static class ShadeLambertGgxSystem
{
    [Update]
    public static void Run(in Camera camera, in Color color, in Normal normal,
                           in Roughness roughness, in Metallic metallic,
                           in Material material, in LightSet lights,
                           ref ShadedRadiance radiance) { }
}
