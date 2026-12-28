using System.Diagnostics;
using System.Runtime.CompilerServices;
using NUnit.Framework;

/// <summary>The calls of tools/private-x11-display.sh that need no X server.</summary>
[TestFixture]
public sealed class PrivateDisplayTests
{
    private string _state = "";

    [SetUp]
    public void SetUp() => _state = Directory.CreateTempSubdirectory("private-display-").FullName;

    [TearDown]
    public void TearDown() => Directory.Delete(_state, recursive: true);

    [Test]
    public void StoppingADisplayThatWasNotStartedDoesNothing()
    {
        var run = Run("stop");
        Assert.That(run.Code, Is.Zero, run.Output);
        Assert.That(run.Output, Is.Empty);
    }

    [Test]
    public void AnUnknownActionIsRefused()
    {
        var run = Run("bogus");
        Assert.That(run.Code, Is.EqualTo(2), run.Output);
        Assert.That(run.Output, Does.Contain("start|stop <state-dir>"));
    }

    private (int Code, string Output) Run(string action)
    {
        var start = new ProcessStartInfo("bash") { RedirectStandardOutput = true, RedirectStandardError = true };
        foreach (string argument in new[] { Script(), action, _state }) start.ArgumentList.Add(argument);
        using var process = Process.Start(start)!;
        var error = process.StandardError.ReadToEndAsync();
        string output = process.StandardOutput.ReadToEnd() + error.Result;
        process.WaitForExit();
        return (process.ExitCode, output);
    }

    private static string Script([CallerFilePath] string here = "") =>
        Path.GetFullPath(Path.Combine(Path.GetDirectoryName(here)!, "..", "private-x11-display.sh"));
}
