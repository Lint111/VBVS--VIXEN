using System.Globalization;
using System.Text.RegularExpressions;

/// <summary>One span of the editor's [RECIPE/latency] trace. Times are microseconds of the editor's steady clock.</summary>
internal sealed record Span(string Phase, long? Tick, int Action, long Start, long End)
{
    public double Milliseconds => (End - Start) / 1000.0;
}

/// <summary>
/// The spans in an editor log. Only a benchmark build (UNDERSET_NATIVE_BENCHMARK) writes them. Ticks count updates and
/// begin before the channel's frame numbers do; a dispatch appears in both, so it gives the distance.
/// </summary>
internal sealed partial class LatencyTrace
{
    private const int LiveInput = -1;   // a click or key in the window
    private static readonly string[] Phases = ["recipe_text", "flatten", "registry", "shader_request", "bake", "publish", "compile", "materialize", "render"];
    private readonly List<Span> _spans = [];
    private readonly List<(long After, bool FromBuffer)> _shaders = [];   // of the primary rays

    public LatencyTrace(string log)
    {
        var open = new Dictionary<(string, long?), (long Start, int Action)>();
        long latest = 0;
        foreach (string line in File.ReadLines(log))
        {
            if (Splice().Match(line) is { Success: true } splice) _shaders.Add((latest, splice.Groups["tape"].Value == "1"));
            if (Line().Match(line) is not { Success: true } match) continue;
            string phase = match.Groups["phase"].Value;
            long? tick = match.Groups["tick"].Success ? long.Parse(match.Groups["tick"].Value, CultureInfo.InvariantCulture) : null;
            long time = long.Parse(match.Groups["time"].Value, CultureInfo.InvariantCulture);
            latest = Math.Max(latest, time);
            if (match.Groups["edge"].Value == "begin")
            {
                int action = match.Groups["action"].Success ? int.Parse(match.Groups["action"].Value, CultureInfo.InvariantCulture) : LiveInput;
                if (!open.TryAdd((phase, tick), (time, action)) && phase != "frame")
                    throw new MeasurementException($"the trace begins '{phase}' of tick {tick} twice");
            }
            else if (open.Remove((phase, tick), out var begin)) _spans.Add(new(phase, tick, begin.Action, begin.Start, time));
            else if (phase != "frame") throw new MeasurementException($"the trace ends '{phase}' of tick {tick} without a begin");
        }
        // An update that the shutdown cuts short leaves half a frame; Frame() reports it if a measurement needs it.
        if (open.Keys.FirstOrDefault(key => key.Item1 != "frame") is { Item1: { } unfinished })
            throw new MeasurementException($"the trace does not end '{unfinished}'; the editor stopped in the middle of it");
        if (_spans.Count == 0)
            throw new MeasurementException("the editor wrote no latency trace; only a benchmark build does (UNDERSET_NATIVE_BENCHMARK=ON)");
        if (_shaders.Count == 0) throw new MeasurementException("the editor's log does not name its render route (PREP_SPLICE)");
        if (_spans.Any(span => span.Phase == "dispatch" && span.Action == LiveInput))
            throw new MeasurementException("the trace contains live input: somebody used the editor's window during the run");
        Dispatches = [.. _spans.Where(span => span.Phase == "dispatch").OrderBy(span => span.Start)];
    }

    public IReadOnlyList<Span> Dispatches { get; }

    /// <summary>
    /// Where the shaders have the numbers of a recipe from. "editor": from a buffer, so that a new value needs no new shader.
    /// "game": constants in the shader. Times of one route say nothing about the other.
    /// </summary>
    public string RenderRoute => _shaders.Select(shader => shader.FromBuffer).Distinct().ToArray() is [var fromBuffer]
        ? fromBuffer ? "editor" : "game" : throw new MeasurementException("the render route changed during the run");

    /// <summary>How many times the shader of the primary rays was built in a stretch of time; 0 for an edit that only sends values.</summary>
    public int ShaderBuildsBetween(long start, long end) => _shaders.Count(shader => shader.After >= start && shader.After < end);

    /// <summary>The span of an update and the render after it.</summary>
    public Span Frame(long tick) => _spans.FirstOrDefault(span => span.Phase == "frame" && span.Tick == tick)
        ?? throw new MeasurementException($"the trace has no frame for tick {tick}");

    /// <summary>
    /// What the frame thread did in a stretch of time, in ms per phase. The renderer compiles and uploads inside "render", and
    /// shader requests are inside "registry"; the "_exclusive" entries are those two without what is inside them.
    /// </summary>
    public Dictionary<string, double> PhasesBetween(long start, long end)
    {
        Span[] inside = [.. _spans.Where(span => span.Start >= start && span.End <= end)];
        var result = Phases.ToDictionary(phase => phase, phase => inside.Where(span => span.Phase == phase).Sum(span => span.Milliseconds));
        Span[] renders = [.. inside.Where(span => span.Phase == "render")];
        result["registry_exclusive"] = result["registry"] - result["shader_request"];
        result["render_exclusive"] = result["render"] - inside
            .Where(span => span.Phase is "compile" or "materialize" && renders.Any(render => render.Start <= span.Start && span.End <= render.End))
            .Sum(span => span.Milliseconds);
        return result;
    }

    [GeneratedRegex(@"\[RECIPE/latency\] phase=(?<phase>\w+) edge=(?<edge>begin|end)(?: tick=(?<tick>-?\d+))?(?: action=(?<action>-?\d+))? wall_us=(?<time>\d+)")]
    private static partial Regex Line();

    [GeneratedRegex(@"\[PREP_SPLICE\] consumer=BodyInstanceRayMarch .*\btape_axis=(?<tape>[01])")]
    private static partial Regex Splice();
}

/// <summary>The run happened, but it does not support a number.</summary>
internal sealed class MeasurementException(string message) : Exception(message);
