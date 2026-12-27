using Yeroket.Util.KernelFramework;

namespace Vixen.Animation
{
    public static class RecipeFrame
    {
        // The producer supplies normalized time (including any easing). Typed or
        // discrete arguments are opaque words. Do no arithmetic on those bits.
        [KernelCallable]
        public static float FrameArgument(float start, float end, float phase, uint continuous)
        {
            if (phase >= 1.0f) return end;
            if (continuous == 0u || phase <= 0.0f || start == end) return start;
            return start * (1.0f - phase) + end * phase;
        }
    }
}
