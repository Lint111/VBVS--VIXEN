using System.Collections.Concurrent;
using System.Diagnostics;
using System.Text.Json.Nodes;
using System.Text.RegularExpressions;

/// <summary>An edit by the name and parameters of its AppFlow action.</summary>
internal sealed record EditCase(string Name, string Action, JsonObject Parameters);

/// <summary>One edit of a run and the pictures around it.</summary>
internal sealed record EditSample(string Step, int Repetition, long Frame, EditProgress? Progress, int Missed);

/// <summary>
/// What one editor process did: its edits, in the order of the trace's dispatches, how fast its frames were before them, and
/// the frames in which it may have worked on a picture for a file (the editor encodes it between two frames, for hundreds of ms).
/// </summary>
internal sealed record CaseCapture(Region Region, IReadOnlyList<EditSample> Samples, (long First, long Last) Undisturbed,
    (long First, long Last) Observed, IReadOnlyList<double> ReadbackCosts, IReadOnlyList<(long First, long Last)> SavedPictures);

/// <summary>
/// One editor process, started as a person starts it, with its own shader cache, so that the first edit of a case compiles
/// what a first edit compiles. (The graphics driver keeps a cache of its own, which this program cannot empty.)
/// </summary>
internal sealed class EditorRun : IAsyncDisposable
{
    private const int WarmUpFrames = 64, QuietFrames = 32, FramesAtRest = 3 * EditProgress.JitterCycle, RegionSize = 192;
    private readonly Process _process;
    private readonly StreamWriter _log;
    private readonly string _logPath;
    private readonly CancellationTokenSource _stop;
    private readonly Signal _output;

    private EditorRun(Process process, StreamWriter log, string logPath, CancellationTokenSource stop, Signal output) =>
        (_process, _log, _logPath, _stop, _output) = (process, log, logPath, stop, output);

    /// <summary>Runs one case and leaves the editor's log in run.log and pictures of the settled edits beside it.</summary>
    public static async Task<CaseCapture> Capture(Options options, EditCase edit, string directory)
    {
        Directory.CreateDirectory(directory);
        await using EditorRun run = Start(options, directory);
        try { return await run.Drive(options, edit, directory); }
        catch (OperationCanceledException) when (run._process.HasExited)
        {
            throw new MeasurementException($"the editor ended early (exit {run._process.ExitCode}); last output from {run._logPath}:\n{run.LastOutput()}");
        }
        catch (OperationCanceledException)
        {
            throw new MeasurementException($"no result after {options.HangGuard.TotalMinutes:0} minutes; last output from {run._logPath}:\n{run.LastOutput()}");
        }
    }

    private static EditorRun Start(Options options, string directory)
    {
        // The editor saves beside its document, and an unsaved copy keeps the build's own file as it is.
        string document = Path.Combine(directory, Path.GetFileName(options.Document));
        File.Copy(options.Document, document, overwrite: true);
        string cache = Path.Combine(directory, "cache"), descriptor = Descriptor(directory);
        if (Directory.Exists(cache)) Directory.Delete(cache, recursive: true);
        File.Delete(descriptor);

        var start = new ProcessStartInfo(options.Editor)
        {
            WorkingDirectory = Path.GetDirectoryName(options.Editor)!, RedirectStandardOutput = true, RedirectStandardError = true,
        };
        start.ArgumentList.Add(document);
        foreach (var (name, value) in options.Environment) start.Environment[name] = value;
        start.Environment["VIXEN_APPFLOW_DESCRIPTOR"] = descriptor;
        start.Environment["VIXEN_EDITOR_LATENCY_TRACE"] = "1";
        start.Environment["VIXEN_PREP_NODE_STATS"] = "1";   // names the render route of every shader it builds
        start.Environment["VIXEN_CACHE_DIR"] = cache;
        start.Environment["VIXEN_EDITOR_TEST_CAMERA"] = "top-down";   // where the edits of the sample document show

        string logPath = Path.Combine(directory, "run.log");
        var log = new StreamWriter(logPath) { AutoFlush = true };
        var process = new Process { StartInfo = start, EnableRaisingEvents = true };
        var stop = new CancellationTokenSource(options.HangGuard, options.Clock);
        var output = new Signal();
        DataReceivedEventHandler write = (_, line) =>
        {
            if (line.Data == null) return;
            lock (log) log.WriteLine(line.Data);
            output.Set();
        };
        process.OutputDataReceived += write;
        process.ErrorDataReceived += write;
        process.Exited += (_, _) => { try { stop.Cancel(); } catch (ObjectDisposedException) { } };
        process.Start();
        process.BeginOutputReadLine();
        process.BeginErrorReadLine();
        return new EditorRun(process, log, logPath, stop, output);
    }

    private async Task<CaseCapture> Drive(Options options, EditCase edit, string directory)
    {
        CancellationToken stop = _stop.Token;
        EditorChannel channel = await Connect(Descriptor(directory), stop);
        await channel.AwaitLivePicture(stop);
        await channel.AwaitFrame(await channel.Frame(stop) + WarmUpFrames, stop);
        Region region = options.Region ?? await BodyRegion(channel, stop);
        var pictureFiles = new List<(long, long)> { await SavePicture(channel, Path.Combine(directory, "before.png"), stop) };

        long quiet = await channel.Frame(stop) + 2;
        await channel.AwaitFrame(quiet + QuietFrames, stop);
        (long, long) undisturbed = (quiet, quiet + QuietFrames - 1), observed = default;

        var samples = new List<EditSample>();
        var costs = new List<double>();
        for (int repetition = 1; repetition <= options.Repetitions; ++repetition)
        {
            (string Name, string Action, JsonObject Parameters)[] steps = repetition == 1
                ? [("edit", edit.Action, edit.Parameters), ("undo", "Undo", []), ("redo", "Redo", [])]
                : [("undo", "Undo", []), ("redo", "Redo", [])];
            foreach (var step in steps)
            {
                var series = new PictureSeries(channel, region, await channel.Frame(stop) + 6, stop);
                await series.Contains(QuietFrames, firstFrame: 0);
                JsonNode reply = await channel.Call("appflow.dispatch",
                    new JsonObject { ["actionId"] = step.Action, ["params"] = step.Parameters.DeepClone() }, stop);
                string result = (string)reply["dispatchResult"]!["name"]!;
                if (result != "Ok") throw new MeasurementException($"the editor answered {step.Action} with {result}");
                long frame = (long)reply["frame"]!;

                await channel.AwaitFrame(frame, stop);
                await channel.AwaitLivePicture(stop);
                long rest = await channel.Frame(stop) + FramesAtRest;
                SortedList<long, float[]> pictures;
                EditProgress? progress;
                while (true)
                {
                    await series.Contains(EditProgress.JitterCycle, rest);
                    progress = EditProgress.Of(pictures = series.Snapshot(), frame);
                    if (progress is not { AtRest: false }) break;
                    // An average that is still moving is not the end of the change; look again after another cycle.
                    rest = pictures.Keys.Last() + 1;
                }
                await series.Finish();
                if (observed == default) observed = (pictures.Keys.First(), frame - 1);
                samples.Add(new(step.Name, repetition, frame, progress, series.Missed));
                costs.AddRange(series.Costs);
                pictureFiles.Add(await SavePicture(channel, Path.Combine(directory, $"{step.Name}-{repetition}.png"), stop));
            }
        }
        using var shutdown = new CancellationTokenSource(options.HangGuard, options.Clock);   // from here on the end of the process is no failure
        try { await channel.Call("appflow.quit", null, shutdown.Token); }
        catch (IOException) { }   // it was gone before it answered
        await _process.WaitForExitAsync(shutdown.Token);
        return new(region, samples, undisturbed, observed, costs, pictureFiles);
    }

    private async Task<EditorChannel> Connect(string descriptor, CancellationToken stop)
    {
        while (true)
        {
            Task line = _output.Next;
            try
            {
                var channel = new EditorChannel(descriptor);
                await channel.Frame(stop);
                return channel;
            }
            // Until the frame loop runs, the descriptor is missing or half written. The editor logs a line when it has written
            // it, and a benchmark build traces every frame, so another line always follows.
            catch (Exception error) when (error is IOException or System.Text.Json.JsonException or System.Net.Sockets.SocketException) { }
            await line.WaitAsync(stop);
        }
    }

    /// <summary>The middle of the document's body on the screen. Reading all of it in every frame would slow the frames that are timed.</summary>
    private static async Task<Region> BodyRegion(EditorChannel channel, CancellationToken stop)
    {
        var body = new JsonObject { ["type"] = "sceneInstance", ["reference"] = new JsonObject { ["type"] = "bodyInstance", ["index"] = 0 } };
        JsonNode bounds = await channel.Call("appflow.readback", new JsonObject { ["format"] = "raw", ["selection"] = body }, stop);
        int Side(string size, string native) => Math.Min(RegionSize, Math.Min((int)bounds[size]!, (int)bounds[native]!)) / 4 * 4;
        int width = Side("width", "nativeWidth"), height = Side("height", "nativeHeight");
        return new((int)bounds["x"]! + ((int)bounds["width"]! - width) / 2, (int)bounds["y"]! + ((int)bounds["height"]! - height) / 2, width, height);
    }

    /// <summary>Returns the frames from the request to the answer.</summary>
    private static async Task<(long First, long Last)> SavePicture(EditorChannel channel, string path, CancellationToken stop)
    {
        long first = await channel.Frame(stop);
        JsonNode picture = await channel.Call("appflow.readback",
            new JsonObject { ["format"] = "png", ["selection"] = new JsonObject { ["type"] = "fullFrame" } }, stop);
        await File.WriteAllBytesAsync(path, Convert.FromBase64String((string)picture["pixelsBase64"]!), stop);
        return (first, await channel.Frame(stop) + 1);   // the channel counts finished frames; the answer may come from the one after them
    }

    private static string Descriptor(string directory) => Path.Combine(directory, "channel.json");

    private string LastOutput()
    {
        if (_process.HasExited) _process.WaitForExit();   // without a limit it also waits for the last lines, which arrive after the exit
        return string.Join('\n', ReadLog(_logPath).TakeLast(40));
    }

    /// <summary>The anti-aliasing that the editor chose; it writes the choice whenever it builds its render graph.</summary>
    public static string AntiAliasing(string logPath) =>
        ReadLog(logPath).Select(line => Regex.Match(line, @"Anti-aliasing provider: (\S+)")).LastOrDefault(match => match.Success)?.Groups[1].Value
        ?? throw new MeasurementException("the editor's log does not name its anti-aliasing; the build has no log output (VIXEN_LOG_OUTPUT)");

    private static string[] ReadLog(string path)
    {
        using var reader = new StreamReader(new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite));
        return reader.ReadToEnd().Split('\n');
    }

    public async ValueTask DisposeAsync()
    {
        if (!_process.HasExited) _process.Kill(entireProcessTree: true);
        await _process.WaitForExitAsync();   // also until the last line of output is in the log
        _process.Dispose();
        await _log.DisposeAsync();
        _stop.Dispose();
    }
}
