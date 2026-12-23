using System.Diagnostics;
using System.Runtime.InteropServices;

/// <summary>
/// One application run. It has its own process group, so that a run that ends, exceeds its limit or loses its caller leaves
/// nothing behind, and it writes a line every 30 s: its log goes to a file, and the queue stops a silent job.
/// </summary>
internal static class CaptureRun
{
    private static readonly TimeSpan Limit = TimeSpan.FromSeconds(300), Grace = TimeSpan.FromSeconds(10), Heartbeat = TimeSpan.FromSeconds(30);
    private const int Terminate = 15, Kill = 9;

    /// <summary>Returns whether the command ended with exit code 0; prints the end of its log when it did not.</summary>
    public static bool Start(string name, string workingDirectory, string log, IEnumerable<(string, string)> environment, params string[] command)
    {
        var start = new ProcessStartInfo("setsid") { WorkingDirectory = workingDirectory, RedirectStandardOutput = true, RedirectStandardError = true };
        foreach (string argument in command) start.ArgumentList.Add(argument);
        start.Environment.Remove(CaptureEnvironment.LambertShading);
        foreach (var (key, value) in environment) start.Environment[key] = value;

        using var output = new StreamWriter(log) { AutoFlush = true };
        using var process = new Process { StartInfo = start };
        DataReceivedEventHandler write = (_, line) => { if (line.Data != null) lock (output) output.WriteLine(line.Data); };
        process.OutputDataReceived += write;
        process.ErrorDataReceived += write;
        var clock = Stopwatch.StartNew();
        process.Start();
        int group = process.Id;   // setsid makes itself the leader of a new group and then becomes the command
        using var terminated = PosixSignalRegistration.Create(PosixSignal.SIGTERM, _ => Signal(group, Terminate));
        using var interrupted = PosixSignalRegistration.Create(PosixSignal.SIGINT, _ => Signal(group, Terminate));
        process.BeginOutputReadLine();
        process.BeginErrorReadLine();

        bool ended;
        while (!(ended = process.WaitForExit(Heartbeat)) && clock.Elapsed < Limit)
            Console.WriteLine($"[heartbeat] {name} capture running {clock.Elapsed.TotalSeconds:0}s, log {new FileInfo(log).Length} bytes");
        if (!ended)
        {
            Signal(group, Terminate);
            process.WaitForExit(Grace);
        }
        Signal(group, Kill);   // whatever the run left behind, which would also keep its output open
        process.WaitForExit();
        if (ended && process.ExitCode == 0) return true;

        Console.Error.WriteLine($"{name} capture failed ({(ended ? $"exit {process.ExitCode}" : $"stopped after {Limit.TotalSeconds:0} s")}); last output from {log}:");
        lock (output) output.Flush();
        foreach (string line in File.ReadLines(log).TakeLast(80)) Console.Error.WriteLine(line);
        return false;
    }

    private static void Signal(int group, int signal) => _ = kill(-group, signal);   // a group that is already gone is fine

    [DllImport("libc")]
    private static extern int kill(int pid, int signal);
}
