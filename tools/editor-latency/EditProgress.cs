/// <summary>
/// When an edit becomes visible. Temporal anti-aliasing moves the samples a little in every frame and blends in the frames
/// before, so every frame differs from the last one and "the first changed pixel" says nothing. Instead, the average
/// picture over a jitter cycle before the edit and the one after it give the change that the edit makes, and each frame is
/// placed on the way from the first to the second: 0 shows the old picture, 1 the new one.
/// </summary>
internal sealed class EditProgress
{
    /// <summary>The editor's jitter repeats after this many frames (kReconstructionJitterCycle).</summary>
    public const int JitterCycle = 16;

    /// <summary>An edit is visible from this part of its change on, and settled when no later frame is further from the end than <see cref="Rest"/>.</summary>
    public const double Visible = 0.05, Rest = 0.1;

    private const float ChangedLevels = 4;   // of 255, in the average of a block
    private const int ChangedValues = 4;

    private readonly SortedDictionary<long, double> _progress = [];
    private readonly long _editFrame;

    private EditProgress(long editFrame) => _editFrame = editFrame;

    /// <summary>The largest distance from 0 before the edit.</summary>
    public double Noise { get; private set; }

    /// <summary>Needs a jitter cycle of pictures before the edit and one after it. Returns null when the edit does not change the picture.</summary>
    public static EditProgress? Of(SortedList<long, float[]> pictures, long editFrame)
    {
        float[][] earlier = [.. pictures.Where(picture => picture.Key < editFrame).Select(picture => picture.Value)];
        float[] before = Average(earlier.TakeLast(JitterCycle)), after = Average(pictures.Values.TakeLast(JitterCycle));
        int[] changed = [.. Enumerable.Range(0, before.Length).Where(i => Math.Abs(after[i] - before[i]) > ChangedLevels)];
        if (changed.Length < ChangedValues) return null;

        double whole = changed.Sum(i => Square(after[i] - before[i]));
        var result = new EditProgress(editFrame);
        foreach (var (frame, picture) in pictures)
            result._progress[frame] = changed.Sum(i => (double)(picture[i] - before[i]) * (after[i] - before[i])) / whole;
        result.Noise = result._progress.Where(entry => entry.Key < editFrame).Max(entry => Math.Abs(entry.Value));
        return result;
    }

    /// <summary>The first frame that shows the edit, and the first one that could have when frames before it were not read.</summary>
    public (long Frame, long Earliest) FirstVisible() => First(entry => entry.Value >= Visible);

    /// <summary>The first frame from which on the picture stays the new one.</summary>
    public (long Frame, long Earliest) Settled()
    {
        long last = _progress.Where(entry => Math.Abs(entry.Value - 1) > Rest).Max(entry => entry.Key);
        return First(entry => entry.Key > last);
    }

    /// <summary>Whether the last frames have come to rest, so that their average is the end of the change.</summary>
    public bool AtRest => _progress.Values.TakeLast(JitterCycle) is var last && last.Max() - last.Min() < Rest / 2;

    private (long, long) First(Func<KeyValuePair<long, double>, bool> condition)
    {
        long frame = _progress.First(entry => entry.Key >= _editFrame && condition(entry)).Key;
        long previous = _progress.Keys.Where(key => key < frame).Max();
        return (frame, Math.Max(previous + 1, _editFrame));
    }

    private static float[] Average(IEnumerable<float[]> pictures)
    {
        float[]? sum = null;
        int count = 0;
        foreach (float[] picture in pictures)
        {
            sum ??= new float[picture.Length];
            for (int i = 0; i < sum.Length; ++i) sum[i] += picture[i];
            ++count;
        }
        return [.. sum!.Select(value => value / count)];
    }

    private static double Square(double value) => value * value;
}
