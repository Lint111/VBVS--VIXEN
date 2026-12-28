// Measures the time from an edit in the editor to the frame that shows it. Started by tools/measure-editor-latency.sh or .bat.
// It starts the real editor for each case, edits through its AppFlow channel, reads a part of every presented frame back and
// takes the times from the editor's own latency trace. The editor decides about anti-aliasing; the result names its choice.
//
// Times go from the start of the edit's handler to the end of the frame on the CPU (submission and present returned). They
// do not contain the wait before the frame that handles the edit, nor the display. GPU work after the present is not in them.
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;

try { return await Measurement.Run(Options.Parse(args), Console.Error); }
catch (UsageException error)
{
    Console.Error.WriteLine(error.Message);
    return 2;
}

internal static class Measurement
{
    /// <summary>Runs every case and writes measurements.json. Returns 0 when each edit of each case has its times, else 1.</summary>
    public static async Task<int> Run(Options options, TextWriter failures)
    {
        var report = new JsonObject
        {
            ["editor"] = options.Editor, ["document"] = options.Document, ["render_route"] = null, ["presentation"] = options.Offscreen ? "offscreen" : "window",
            ["anti_aliasing"] = null, ["anti_aliasing_requested"] = Environment.GetEnvironmentVariable("VIXEN_ANTI_ALIASING"), ["cases"] = new JsonArray(),
        };
        bool complete = true;
        foreach (EditCase edit in options.Cases)
        {
            string directory = Path.Combine(options.Output, edit.Name), log = Path.Combine(directory, "run.log");
            JsonObject result;
            try
            {
                CaseCapture capture = await EditorRun.Capture(options, edit, directory);
                report["anti_aliasing"] = EditorRun.AntiAliasing(log);
                var trace = new LatencyTrace(log);
                report["render_route"] = trace.RenderRoute;
                result = Results.Of(edit, capture, trace);
            }
            // Each case has its own editor, so the others still count.
            catch (Exception error) when (error is MeasurementException or ChannelRefusal)
            {
                failures.WriteLine($"{edit.Name} not measured: {error.Message}");
                result = new JsonObject { ["name"] = edit.Name, ["not_measured"] = error.Message };
            }
            report["cases"]!.AsArray().Add(result);
            File.WriteAllText(Path.Combine(options.Output, "measurements.json"), report.ToJsonString(new JsonSerializerOptions { WriteIndented = true }) + "\n");
            complete &= result["not_measured"] == null && Results.Print(result, $"{report["render_route"]} route, anti-aliasing {report["anti_aliasing"]}");
        }
        return complete ? 0 : 1;
    }
}

internal static class Results
{
    private const double LargestNoise = EditProgress.Visible / 2;

    public static JsonObject Of(EditCase edit, CaseCapture capture, LatencyTrace trace)
    {
        if (trace.Dispatches.Count != capture.Samples.Count)
            throw new MeasurementException($"the trace has {trace.Dispatches.Count} edits, but {capture.Samples.Count} were sent");
        long ticksAhead = trace.Dispatches[0].Tick!.Value - capture.Samples[0].Frame;
        var edits = new JsonArray();
        List<(long First, long Last)> timed = [capture.Undisturbed, capture.Observed];
        foreach (var (sample, dispatch) in capture.Samples.Zip(trace.Dispatches))
        {
            if (dispatch.Tick - sample.Frame != ticksAhead)
                throw new MeasurementException($"the trace and the channel count frames differently at {sample.Step} {sample.Repetition}");
            if (sample.Progress is { } moving && moving.Noise > LargestNoise)
                throw new MeasurementException($"the picture was not still before {sample.Step} {sample.Repetition}: it moved by {moving.Noise:0.###} of the edit's change");

            var result = new JsonObject
            {
                ["step"] = sample.Step, ["repetition"] = sample.Repetition, ["frame"] = sample.Frame, ["handler_ms"] = dispatch.Milliseconds,
                ["visible"] = null, ["settled"] = null, ["noise"] = sample.Progress?.Noise, ["frames_not_read"] = sample.Missed,
            };
            if (sample.Progress is { } progress)
            {
                var visible = progress.FirstVisible();
                result["visible"] = Reached(visible, sample.Frame, dispatch, trace, ticksAhead);
                var settled = progress.Settled();
                result["settled"] = Reached(settled, sample.Frame, dispatch, trace, ticksAhead);
                timed.Add((sample.Frame, settled.Frame));
                long shown = trace.Frame(visible.Frame + ticksAhead).End;
                result["shader_builds_until_visible"] = trace.ShaderBuildsBetween(dispatch.Start, shown);
                result["phases_ms_until_visible"] = JsonSerializer.SerializeToNode(
                    trace.PhasesBetween(dispatch.Start, shown));
            }
            edits.Add(result);
        }
        return new JsonObject
        {
            ["name"] = edit.Name, ["action"] = edit.Action, ["parameters"] = edit.Parameters.DeepClone(), ["region"] = capture.Region.ToString(),
            // Reading pictures back slows the frames that are timed; these three show by how much.
            ["frame_ms_p50"] = FrameTime(capture.Undisturbed), ["frame_ms_p50_while_reading"] = FrameTime(capture.Observed),
            ["readback_ms_p50"] = Median(capture.ReadbackCosts),
            ["pictures_saved"] = capture.SavedPictures.Count,
            ["pictures_saved_in_timed_frames"] = capture.SavedPictures.Count(picture => timed.Any(span => picture.First <= span.Last && span.First <= picture.Last)),
            ["edits"] = edits,
        };

        double FrameTime((long First, long Last) frames)
        {
            // From one frame's end to the next, which also holds what the trace has no span for.
            var ends = Enumerable.Range(0, (int)(frames.Last - frames.First + 1)).Select(i => trace.Frame(frames.First + i + ticksAhead).End).ToArray();
            return Median(ends.Zip(ends.Skip(1), (earlier, later) => (later - earlier) / 1000.0));
        }
    }

    private static JsonObject Reached((long Frame, long Earliest) at, long editFrame, Span dispatch, LatencyTrace trace, long ticksAhead) => new()
    {
        ["ms"] = (trace.Frame(at.Frame + ticksAhead).End - dispatch.Start) / 1000.0,
        ["frames"] = at.Frame - editFrame + 1,   // 1: the frame that handled the edit shows it
        ["frames_at_least"] = at.Earliest - editFrame + 1,
    };

    /// <summary>Returns whether every edit of the case was seen.</summary>
    public static bool Print(JsonObject result, string conditions)
    {
        Console.WriteLine(FormattableString.Invariant(
            $"{result["name"]} ({conditions}): frame {(double)result["frame_ms_p50"]!:0.0} ms, {(double)result["frame_ms_p50_while_reading"]!:0.0} ms while reading; {result["pictures_saved_in_timed_frames"]} of {result["pictures_saved"]} saved pictures in timed frames"));
        bool seen = true;
        foreach (JsonNode? edit in result["edits"]!.AsArray())
        {
            string name = $"  {edit!["step"]} {edit["repetition"]}: ";
            if (edit["visible"] is not { } visible)
            {
                seen = false;
                Console.WriteLine(name + $"no change in the region {result["region"]}; choose another with --region");
                continue;
            }
            JsonNode settled = edit["settled"]!;
            Console.WriteLine(FormattableString.Invariant(
                $"{name}visible after {(double)visible["ms"]!:0.0} ms (frame {visible["frames"]}), settled after {(double)settled["ms"]!:0.0} ms (frame {settled["frames"]})"));
        }
        return seen;
    }

    private static double Median(IEnumerable<double> values)
    {
        double[] sorted = [.. values.Order()];
        return sorted.Length == 0 ? 0 : sorted[sorted.Length / 2];
    }
}

internal sealed record Options(string Editor, string Document, string Output, IReadOnlyList<EditCase> Cases, Region? Region, int Repetitions,
    bool Offscreen, TimeSpan HangGuard, (string, string)[] Environment)
{
    /// <summary>The clock of the hang guard, the only thing here that depends on time.</summary>
    public TimeProvider Clock { get; init; } = TimeProvider.System;

    private const string Usage = """
        Usage: tools/measure-editor-latency.sh --editor PROGRAM --output DIRECTORY [options]
          --document FILE          the document to edit (default: the build's sample_tri_layer.vxd)
          --case NAME              parameter, toggle, create, delete or reorder of the sample document; repeatable (default: all)
          --edit NAME ACTION JSON  another case: an AppFlow action and its parameters, for example
                                   --edit blend SetLayerBlend '{"layerIndex":1,"radius":0.4}'
          --region X,Y,W,H         the pixels to watch (default: 192x192 in the middle of the body)
          --size WxH               the window (default 1280x720)
          --repeat N               undo and redo the edit N times (default 3)
          --offscreen              without a window; for a session that has no desktop
          --hang-guard MINUTES     give up on an editor that does not finish (default 60)
        PROGRAM must be the vixen_editor of a benchmark build (UNDERSET_NATIVE_BENCHMARK=ON).
        """;

    private static readonly EditCase[] SampleCases =
    [
        new("parameter", "SetParameter", new() { ["parameterIndex"] = 0, ["value"] = 1.2 }),
        new("toggle", "ToggleLayer", new() { ["layerIndex"] = 2 }),
        new("create", "CreatePrimitiveLayer", new() { ["primitive"] = "Sphere" }),
        new("delete", "DeleteLayer", new() { ["layerIndex"] = 2 }),
        new("reorder", "MoveLayerUp", new() { ["layerIndex"] = 2 }),
    ];

    public static Options Parse(string[] arguments)
    {
        string? editor = null, document = null, output = null;
        string size = "1280x720";
        var cases = new List<EditCase>();
        Region? region = null;
        int repetitions = 3, guard = 60;
        bool offscreen = false;
        string repository = arguments.Length > 0 ? arguments[0] : throw new UsageException(Usage);
        var rest = new Queue<string>(arguments.Skip(1));
        string Next() => rest.TryDequeue(out string? value) ? value : throw new UsageException(Usage);
        try
        {
            while (rest.TryDequeue(out string? option))
                switch (option)
                {
                    case "--editor": editor = Path.GetFullPath(Next()); break;
                    case "--document": document = Path.GetFullPath(Next()); break;
                    case "--output": output = Path.GetFullPath(Next()); break;
                    case "--case": string name = Next(); cases.Add(SampleCases.Single(edit => edit.Name == name)); break;
                    case "--edit": cases.Add(new(Next(), Next(), JsonNode.Parse(Next())!.AsObject())); break;
                    case "--region":
                        int[] numbers = [.. Next().Split(',').Select(number => int.Parse(number, CultureInfo.InvariantCulture))];
                        region = new(numbers[0], numbers[1], numbers[2], numbers[3]);
                        break;
                    case "--size": size = Next(); break;
                    case "--repeat": repetitions = int.Parse(Next(), CultureInfo.InvariantCulture); break;
                    case "--offscreen": offscreen = true; break;
                    case "--hang-guard": guard = int.Parse(Next(), CultureInfo.InvariantCulture); break;
                    default: throw new UsageException($"unknown option {option}\n{Usage}");
                }
        }
        catch (Exception error) when (error is FormatException or InvalidOperationException or JsonException or IndexOutOfRangeException)
        {
            throw new UsageException($"{error.Message}\n{Usage}");
        }
        if (editor == null || output == null || size.Split('x') is not [var width, var height] || repetitions < 1) throw new UsageException(Usage);

        string build = Path.GetDirectoryName(Path.GetDirectoryName(editor))!;
        document ??= Path.Combine(build, "recipe-documents", "sample_tri_layer.vxd");
        if (!File.Exists(editor)) throw new UsageException("The editor is missing: " + editor);
        if (!File.Exists(document)) throw new UsageException("The document is missing: " + document);
        if (CaptureEnvironment.Configured(build, "UNDERSET_NATIVE_BENCHMARK") is { } benchmark && benchmark != "ON")
            throw new UsageException($"{editor} writes no latency trace; only a benchmark build does (UNDERSET_NATIVE_BENCHMARK=ON)");
        List<(string, string)> environment = [("VIXEN_WINDOW_WIDTH", width), ("VIXEN_WINDOW_HEIGHT", height)];
        if (offscreen) environment.Add(("VIXEN_HEADLESS", "1"));
        if (!OperatingSystem.IsWindows()) environment.AddRange(CaptureEnvironment.Vulkan(build, repository));
        return new(editor, document, output, cases.Count > 0 ? cases : SampleCases, region, repetitions, offscreen, TimeSpan.FromMinutes(guard), [.. environment]);
    }
}
