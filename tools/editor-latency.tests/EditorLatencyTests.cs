using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text.Json.Nodes;
using NUnit.Framework;

/// <summary>Runs the editor latency tool against stand-in/, a program with the editor's channel, trace and anti-aliased picture.</summary>
[TestFixture]
public sealed class EditorLatencyTests
{
    private string _root = "";

    // The stand-in is a program of its own, which does not find a .NET that is only on the PATH.
    [OneTimeSetUp]
    public void StartTheStandInWithTheRuntimeOfTheTests() =>
        Environment.SetEnvironmentVariable("DOTNET_ROOT", Path.GetFullPath(Path.Combine(RuntimeEnvironment.GetRuntimeDirectory(), "..", "..", "..")));

    [SetUp]
    public void SetUp()
    {
        _root = Directory.CreateTempSubdirectory("editor-latency-").FullName;
        File.WriteAllText(Path.Combine(_root, "sample.vxd"), "compiled sample");
    }

    [TearDown]
    public void TearDown() => Directory.Delete(_root, recursive: true);

    // The stand-in draws an edit 3 frames after the one that handles it. A frame takes 10 ms of its clock; the handler starts
    // 0.1 ms into a frame or, between two frames, 1 ms before the next one, and a frame's work ends after 6.5 ms. A tenth of
    // the new picture is in the first frame that has it; 9/10 are reached with the 22nd.
    [TestCase("taa", 25)]
    [TestCase("none", 4)]
    public void ARunMeasuresWhenAnEditReachesTheScreen(string antiAliasing, int settled)
    {
        var run = Run([("STAND_IN_ANTI_ALIASING", antiAliasing)]);
        Assert.That(run.Code, Is.Zero, run.Output);
        JsonNode report = Report();
        Assert.That((string)report["anti_aliasing"]!, Is.EqualTo(antiAliasing));
        Assert.That((string)report["render_route"]!, Is.EqualTo("editor"));
        Assert.That(run.Output, Does.Contain("; 0 of 6 saved pictures in timed frames"));
        JsonArray edits = report["cases"]![0]!["edits"]!.AsArray();
        Assert.That(edits.Select(edit => $"{edit!["step"]} {edit["repetition"]}"), Is.EqualTo(new[] { "edit 1", "undo 1", "redo 1", "undo 2", "redo 2" }));
        foreach (JsonNode? edit in edits)
        {
            string text = edit!.ToJsonString();
            Assert.That((long)edit["visible"]!["frames"]!, Is.EqualTo(4), text);
            Assert.That((double)edit["visible"]!["ms"]!, Is.EqualTo(36.4).Or.EqualTo(37.5), text);
            Assert.That((long)edit["settled"]!["frames"]!, Is.EqualTo(settled).Within(1), text);
            Assert.That((int)edit["shader_builds_until_visible"]!, Is.EqualTo(1), text);

            JsonNode phases = edit["phases_ms_until_visible"]!;
            Assert.That((double)phases["flatten"]!, Is.EqualTo(0.2).Within(1e-9), text);
            Assert.That((double)phases["compile"]!, Is.EqualTo(8).Within(1e-9), "2 ms in each of 4 frames");
            Assert.That((double)phases["render"]!, Is.EqualTo(20).Within(1e-9), text);
            Assert.That((double)phases["render_exclusive"]!, Is.EqualTo(12).Within(1e-9), text);
        }
    }

    // An edit that the frame of its handler already shows took one frame, not none.
    [Test]
    public void AnEditInTheFrameOfItsHandlerTakesOneFrame()
    {
        var run = Run([("STAND_IN_DELAY", "0")]);
        Assert.That(run.Code, Is.Zero, run.Output);
        foreach (JsonNode? edit in Report()["cases"]![0]!["edits"]!.AsArray())
        {
            Assert.That((long)edit!["visible"]!["frames"]!, Is.EqualTo(1), edit.ToJsonString());
            Assert.That((double)edit["visible"]!["ms"]!, Is.EqualTo(6.4).Or.EqualTo(7.5), edit.ToJsonString());
        }
    }

    // The editor copies one frame in seven, as on a busy machine. The run takes longer, and the result says what it cannot know.
    [Test]
    public void FramesThatWereNotReadWidenTheResult()
    {
        var run = Run([("STAND_IN_BEHAVIOUR", "busy")]);
        Assert.That(run.Code, Is.Zero, run.Output);
        foreach (JsonNode? edit in Report()["cases"]![0]!["edits"]!.AsArray())
        {
            Assert.That((long)edit!["visible"]!["frames"]!, Is.InRange(4, 10), edit.ToJsonString());
            Assert.That((long)edit["visible"]!["frames_at_least"]!, Is.LessThanOrEqualTo(4), edit.ToJsonString());
            Assert.That((long)edit["frames_not_read"]!, Is.GreaterThan(0));
        }
    }

    // The editor's process can be gone before its answer to the last request has been read. Everything is measured by then.
    [Test]
    public void AnEditorThatIsGoneBeforeItsLastAnswerIsMeasured()
    {
        var run = Run([("STAND_IN_BEHAVIOUR", "abrupt")]);
        Assert.That(run.Code, Is.Zero, run.Output);
        Assert.That(Report()["cases"]![0]!["edits"]!.AsArray(), Has.Count.EqualTo(5));
    }

    [Test]
    public void AnEditThatDoesNotShowHasNoTime()
    {
        var run = Run([("STAND_IN_BEHAVIOUR", "unseen")]);
        Assert.That(run.Code, Is.EqualTo(1), run.Output);
        Assert.That(run.Output, Does.Contain("no change in the region"));
        Assert.That(Report()["cases"]![0]!["edits"]![0]!["visible"], Is.Null);
    }

    [TestCase("crash", "the editor ended early (exit 7)", "the reason")]
    [TestCase("untraced", "only a benchmark build", "latency trace")]
    [TestCase("touched", "live input", "not measured")]
    [TestCase("refuse", "SetParameter", "RejectedByState")]
    [TestCase("unfinished", "the trace does not end 'bake'", "not measured")]
    [TestCase("twice", "the trace has 10 edits, but 5 were sent", "not measured")]
    public void ARunThatSupportsNoNumberSaysWhy(string behaviour, string reason, string detail)
    {
        var run = Run([("STAND_IN_BEHAVIOUR", behaviour)]);
        Assert.That(run.Code, Is.EqualTo(1), run.Output);
        Assert.That(run.Output, Does.Contain(reason).And.Contain(detail));
        JsonNode result = Report()["cases"]![0]!;
        Assert.That((string)result["not_measured"]!, Does.Contain(reason));
        Assert.That(result["edits"], Is.Null);
    }

    // The editor stops its frames to encode a picture for a file, so a time that contains one is not the edit's.
    [Test]
    public async Task APictureSavedInATimedFrameIsReported()
    {
        Options options = InProcess();
        string directory = Path.Combine(_root, "out");
        CaseCapture capture = await EditorRun.Capture(options, options.Cases[0], directory);
        var trace = new LatencyTrace(Path.Combine(directory, "run.log"));
        long edit = capture.Samples[0].Frame, before = capture.Undisturbed.First;
        int InTimedFrames(params (long, long)[] pictures) =>
            (int)Results.Of(options.Cases[0], capture with { SavedPictures = pictures }, trace)["pictures_saved_in_timed_frames"]!;
        Assert.That(InTimedFrames((edit + 1, edit + 2), (before - 2, before), (before - 2, before - 1)), Is.EqualTo(2));
    }

    // Runs the tool inside the test, on a clock that the test moves: an hour passes at once, when the editor is stuck.
    [Test]
    public async Task AnEditorThatIsStuckFailsWithTheHangGuard()
    {
        using var stuck = new TcpListener(IPAddress.Loopback, 0);
        stuck.Start();
        var clock = new FakeClock();
        Options options = InProcess("--hang-guard", "60");
        options = options with
        {
            Clock = clock,
            Environment = [.. options.Environment, ("STAND_IN_BEHAVIOUR", "stuck"), ("STAND_IN_STUCK_PORT", ((IPEndPoint)stuck.LocalEndpoint).Port.ToString())],
        };
        var failures = new StringWriter();
        Task<int> run = Measurement.Run(options, failures);
        Task<TcpClient> waiting = stuck.AcceptTcpClientAsync();
        Assert.That(await Task.WhenAny(run, waiting), Is.SameAs(waiting), failures.ToString);
        using TcpClient editor = await waiting;

        Assert.That(clock.Advance(TimeSpan.FromMinutes(59)), Is.Zero, "timers that fired after 59 minutes");
        Assert.That(clock.Advance(TimeSpan.FromMinutes(1)), Is.EqualTo(1), "timers that fired after 60 minutes");
        Assert.That(await run, Is.EqualTo(1));
        Assert.That(failures.ToString(), Does.Contain("parameter not measured: no result after 60 minutes"));
        JsonNode result = Report()["cases"]![0]!;
        Assert.That((string)result["not_measured"]!, Does.StartWith("no result after 60 minutes"));
        Assert.That(result["edits"], Is.Null);
    }

    // Such an editor can run without a line of output, so the tool must not start it and wait. This run goes through the
    // caller that people use, which builds the tool first; the others start the tool itself.
    [Test]
    public void AnEditorWithoutATraceIsNotStarted()
    {
        string build = Path.Combine(_root, "build"), editor = Path.Combine(build, "binaries", "vixen_editor");
        Directory.CreateDirectory(Path.GetDirectoryName(editor)!);
        File.WriteAllText(editor, "not a program");
        File.WriteAllText(Path.Combine(build, "CMakeCache.txt"), "UNDERSET_NATIVE_BENCHMARK:BOOL=OFF\n");
        var run = Run([], editor, throughCaller: true);
        Assert.That(run.Code, Is.EqualTo(2), run.Output);
        Assert.That(run.Output, Does.Contain("only a benchmark build"));
    }

    [TestCase("vixen_editor", "sample.vxd", "The editor is missing: ")]
    [TestCase("sample.vxd", "missing.vxd", "The document is missing: ")]
    public void AMissingFileIsNamedBeforeAnythingStarts(string editor, string document, string reason)
    {
        editor = Path.Combine(_root, editor);
        document = Path.Combine(_root, document);
        string output = Path.Combine(_root, "out");
        var refusal = Assert.Throws<UsageException>(() => Options.Parse([_root, "--editor", editor, "--document", document, "--output", output]));
        Assert.That(refusal!.Message, Is.EqualTo(reason + (File.Exists(editor) ? document : editor)));
        Assert.That(Directory.Exists(output), Is.False);
    }

    private JsonNode Report() => JsonNode.Parse(File.ReadAllText(Path.Combine(_root, "out", "measurements.json")))!;

    private Options InProcess(params string[] more) => Options.Parse([Path.Combine(Tools(), ".."), "--editor", StandIn,
        "--document", Path.Combine(_root, "sample.vxd"), "--output", Path.Combine(_root, "out"), "--case", "parameter", .. more]);

    private static string StandIn => Path.Combine(TestContext.CurrentContext.TestDirectory, "StandInEditor" + (OperatingSystem.IsWindows() ? ".exe" : ""));

    private (int Code, string Output) Run((string Name, string Value)[] environment, string? editor = null, bool throughCaller = false)
    {
        editor ??= StandIn;
        string directory = TestContext.CurrentContext.TestDirectory, framework = Path.GetFileName(directory), configuration = Path.GetFileName(Path.GetDirectoryName(directory)!);
        string tool = Path.Combine(Tools(), "editor-latency", "bin", configuration, framework, "editor-latency.dll");
        string caller = Path.Combine(Tools(), "measure-editor-latency" + (OperatingSystem.IsWindows() ? ".bat" : ".sh"));
        string dotnet = Environment.GetEnvironmentVariable("VIXEN_DOTNET") ?? "dotnet";
        string[] command = !throughCaller ? [dotnet, tool, Path.Combine(Tools(), "..")] : OperatingSystem.IsWindows() ? ["cmd.exe", "/c", caller] : ["bash", caller];
        var start = new ProcessStartInfo(command[0])
        {
            WorkingDirectory = _root, RedirectStandardOutput = true, RedirectStandardError = true,
        };
        string[] arguments = [.. command.Skip(1), "--editor", editor, "--document", Path.Combine(_root, "sample.vxd"), "--output", "out", "--case", "parameter", "--repeat", "2"];
        foreach (string argument in arguments) start.ArgumentList.Add(argument);
        foreach (var (name, value) in environment) start.Environment[name] = value;
        using var process = Process.Start(start)!;
        var error = process.StandardError.ReadToEndAsync();
        string output = process.StandardOutput.ReadToEnd() + error.Result;
        process.WaitForExit();
        return (process.ExitCode, output);
    }

    private static string Tools([CallerFilePath] string here = "") =>
        Path.GetFullPath(Path.Combine(Path.GetDirectoryName(here)!, ".."));
}

/// <summary>A clock that stands still until the test moves it.</summary>
internal sealed class FakeClock : TimeProvider
{
    private readonly List<Timer> _timers = [];
    private DateTimeOffset _now = DateTimeOffset.UnixEpoch;

    public override DateTimeOffset GetUtcNow() => _now;

    public override ITimer CreateTimer(TimerCallback callback, object? state, TimeSpan dueTime, TimeSpan period)
    {
        var timer = new Timer(this, () => callback(state));
        timer.Change(dueTime, period);
        lock (_timers) _timers.Add(timer);
        return timer;
    }

    /// <summary>Returns how many timers fired.</summary>
    public int Advance(TimeSpan time)
    {
        Timer[] due;
        lock (_timers)
        {
            _now += time;
            due = [.. _timers.Where(timer => timer.Due <= _now)];
        }
        foreach (Timer timer in due) timer.Fire();
        return due.Length;
    }

    private sealed class Timer(FakeClock clock, Action fire) : ITimer
    {
        public DateTimeOffset? Due { get; private set; }

        public bool Change(TimeSpan dueTime, TimeSpan period)
        {
            Due = dueTime == Timeout.InfiniteTimeSpan ? null : clock._now + dueTime;
            return true;
        }

        public void Fire()
        {
            Due = null;
            fire();
        }

        public void Dispose() => Due = null;

        public ValueTask DisposeAsync()
        {
            Dispose();
            return ValueTask.CompletedTask;
        }
    }
}
