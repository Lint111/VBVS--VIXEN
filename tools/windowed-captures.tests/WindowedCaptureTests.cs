using System.Diagnostics;
using System.Runtime.CompilerServices;
using NUnit.Framework;

/// <summary>
/// Runs tools/run-vixen-windowed-captures.sh with stand-ins for the two applications and for the producer that drives
/// the editor. Each stand-in records the environment it got and writes the images its run must leave.
/// </summary>
[TestFixture]
public sealed class WindowedCaptureTests
{
    private const string Record = """
        printf '%s|%s|%s\n' "${VK_ICD_FILENAMES:-unset}" "${VK_LAYER_PATH:-unset}" "${VIXEN_TEST_CELSHADE_LAMBERT_GGX:-unset}" >> "$STUB_RECORD"
        """;
    private const string Hud = "#!/usr/bin/env bash\n" + Record + """

        printf '%s' "$VIXEN_HUD_CAPTURE_DIR" > "$STUB_RECORD.hud-dir"
        for frame in 5 45 75; do printf png > "$VIXEN_HUD_CAPTURE_DIR/hud_capture_$frame.png"; done
        """;
    private const string Producer = "#!/usr/bin/env bash\n" + Record + """

        printf '%s\n' "$@" > "$STUB_RECORD.producer"
        for frame in 5 45 75 105; do printf png > "$VIXEN_EDITOR_CAPTURE_DIR/editor_capture_$frame.png"; done
        """;

    private string _root = "";
    private string _runtime = "";
    private string _build = "";
    private string _record = "";

    [SetUp]
    public void SetUp()
    {
        if (!File.Exists("/tmp/.X11-unix/X0")) Assert.Ignore("the runner needs a local X11 socket on :0");
        _root = Directory.CreateTempSubdirectory("windowed-captures-").FullName;
        _build = Path.Combine(_root, "build");
        _runtime = Path.Combine(_build, "bin");
        _record = Path.Combine(_root, "record.txt");
        WriteProgram(Path.Combine(_runtime, "VIXEN"), Hud);
        WriteProgram(Path.Combine(_runtime, "vixen_editor"), "#!/usr/bin/env bash\nexit 1\n");
        WriteProgram(Path.Combine(_root, "path", "python3"), Producer);
        Directory.CreateDirectory(Path.Combine(_build, "recipe-documents"));
        File.WriteAllText(Path.Combine(_build, "recipe-documents", "sample_tri_layer.vxd"), "compiled sample");
    }

    [TearDown]
    public void TearDown()
    {
        if (_root != "") Directory.Delete(_root, recursive: true);
    }

    [Test]
    public void TheProvisionedVulkanDriverReplacesTheInheritedOne()
    {
        File.WriteAllText(Path.Combine(_build, "CMakeCache.txt"),
            "VIXEN_WSL_DZN_ICD:INTERNAL=/opt/vixen/dzn_icd.json\nVIXEN_VULKAN_LAYER_PATH:PATH=/opt/vixen/explicit_layer.d\n");
        var run = Run("captures", ("VK_ICD_FILENAMES", "/opt/stale/other_icd.json"));
        Assert.That(run.Code, Is.Zero, run.Output);
        Assert.That(File.ReadAllLines(_record), Is.EqualTo(new[]
        {
            "/opt/vixen/dzn_icd.json|/opt/vixen/explicit_layer.d|1", "/opt/vixen/dzn_icd.json|/opt/vixen/explicit_layer.d|unset",
        }), "the HUD run takes the legacy shading, the editor run the application's own");
    }

    [Test]
    public void AnInheritedDriverStaysWhenNoneIsProvisioned()
    {
        var run = Run("captures", ("VK_ICD_FILENAMES", "/opt/inherited/icd.json"));
        Assert.That(run.Code, Is.Zero, run.Output);
        Assert.That(File.ReadAllLines(_record).Select(line => line.Split('|')[0]),
            Is.EqualTo(new[] { "/opt/inherited/icd.json", "/opt/inherited/icd.json" }));
    }

    [Test]
    public void AnUnknownShadingModeIsRefusedBeforeAnythingStarts()
    {
        var run = Run("captures", ("VIXEN_CAPTURE_SHADING", "bogus"));
        Assert.That(run.Code, Is.EqualTo(2));
        Assert.That(run.Output, Does.Contain("lambert-ggx or cel"));
        Assert.That(File.Exists(_record), Is.False);
    }

    [Test]
    public void ARelativeCaptureDirectoryIsTheCallers()
    {
        var run = Run("captures");
        Assert.That(run.Code, Is.Zero, run.Output);
        Assert.That(File.ReadAllText(_record + ".hud-dir"), Is.EqualTo(Path.Combine(_root, "captures", "hud")));
        foreach (string image in new[] { "hud/hud_capture_5.png", "hud/hud_capture_75.png", "editor/editor_capture_5.png", "editor/editor_capture_105.png" })
            Assert.That(new FileInfo(Path.Combine(_root, "captures", image)).Length, Is.GreaterThan(0), image);
    }

    [Test]
    public void TheEditorRunGetsItsOwnCopyOfTheCompiledSample()
    {
        var run = Run("captures");
        Assert.That(run.Code, Is.Zero, run.Output);
        string document = Path.Combine(_root, "captures", "editor", "sample_tri_layer.vxd");
        Assert.That(File.ReadAllLines(_record + ".producer"), Does.Contain(document));
        Assert.That(File.ReadAllText(document), Is.EqualTo("compiled sample"));
    }

    [Test]
    public void AFailedRunShowsItsLogAndStopsTheRest()
    {
        WriteProgram(Path.Combine(_runtime, "VIXEN"), "#!/usr/bin/env bash\necho the reason\nexit 7\n");
        var run = Run("captures");
        Assert.That(run.Code, Is.EqualTo(1));
        Assert.That(run.Output, Does.Contain("HUD capture failed (exit 7)").And.Contain("the reason"));
        Assert.That(File.Exists(_record), Is.False, "the editor run did not start");
    }

    [Test]
    public void AMissingImageFailsTheRun()
    {
        WriteProgram(Path.Combine(_root, "path", "python3"), "#!/usr/bin/env bash\nexit 0\n");
        var run = Run("captures");
        Assert.That(run.Code, Is.EqualTo(1));
        Assert.That(run.Output, Does.Contain("Expected native capture was not produced").And.Contain("editor_capture_5.png"));
    }

    [Test]
    public void ProcessesThatOutliveARunAreStopped()
    {
        string pid = Path.Combine(_root, "straggler.pid");
        WriteProgram(Path.Combine(_runtime, "VIXEN"), Hud + $"\nsleep 600 & echo $! > '{pid}'\n");
        var run = Run("captures");
        Assert.That(run.Code, Is.Zero, run.Output);
        string stat = $"/proc/{File.ReadAllText(pid).Trim()}/stat";
        Assert.That(SpinWait.SpinUntil(() => !File.Exists(stat) || File.ReadAllText(stat).Contains(") Z "), TimeSpan.FromMinutes(2)));
    }

    private (int Code, string Output) Run(string captureDirectory, params (string Name, string Value)[] environment)
    {
        var start = new ProcessStartInfo("bash") { WorkingDirectory = _root, RedirectStandardOutput = true, RedirectStandardError = true };
        foreach (string argument in new[] { Runner(), _runtime, "VIXEN", _runtime, "vixen_editor", captureDirectory })
            start.ArgumentList.Add(argument);
        foreach (string name in new[] { "VK_ICD_FILENAMES", "VK_LAYER_PATH", "VIXEN_CAPTURE_SHADING", "VIXEN_TEST_CELSHADE_LAMBERT_GGX" })
            start.Environment.Remove(name);
        start.Environment["DISPLAY"] = ":0";
        start.Environment["STUB_RECORD"] = _record;
        start.Environment["PATH"] = Path.Combine(_root, "path") + ":" + Environment.GetEnvironmentVariable("PATH");
        foreach (var (name, value) in environment) start.Environment[name] = value;
        using var process = Process.Start(start)!;
        var error = process.StandardError.ReadToEndAsync();
        string output = process.StandardOutput.ReadToEnd() + error.Result;
        process.WaitForExit();
        return (process.ExitCode, output);
    }

    private static string Runner([CallerFilePath] string here = "") =>
        Path.GetFullPath(Path.Combine(Path.GetDirectoryName(here)!, "..", "run-vixen-windowed-captures.sh"));

    private static void WriteProgram(string path, string text)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, text);
        File.SetUnixFileMode(path, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
    }
}
