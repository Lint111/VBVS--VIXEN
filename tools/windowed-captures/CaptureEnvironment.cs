using System.Diagnostics;

/// <summary>
/// The variables both applications run with. CTest sets the same ones in VIXEN/cmake/VixenTesting.cmake; this program starts
/// the applications itself, so it reads the provisioned paths from the build's CMake cache.
/// </summary>
internal static class CaptureEnvironment
{
    public const string LambertShading = "VIXEN_TEST_CELSHADE_LAMBERT_GGX";

    /// <summary>The HUD run's shading: lambert-ggx (the default) or cel, which the application takes when the flag is absent.</summary>
    public static (string, string)[] HudShading()
    {
        string mode = Text("VIXEN_CAPTURE_SHADING") ?? "lambert-ggx";
        return mode switch
        {
            "lambert-ggx" => [(LambertShading, "1")],
            "cel" => [],
            _ => throw new UsageException($"VIXEN_CAPTURE_SHADING='{mode}' is not a shading mode (use lambert-ggx or cel); unset it for lambert-ggx."),
        };
    }

    public static (string, string)[] Shared(string buildDirectory, string repository, string captureRoot)
    {
        var result = new List<(string, string)>
        {
            // Captures read pixels back and need no visible window; VIXEN_HIDDEN_WINDOW=0 shows them.
            ("VIXEN_HIDDEN_WINDOW", Text("VIXEN_HIDDEN_WINDOW") ?? "1"),
            ("DISPLAY", Display()),
        };
        // Byte comparisons must not depend on what an earlier run left in the shared cache (T-2901).
        if (Text("VIXEN_CAPTURE_ISOLATED_CACHE") == "1")
        {
            foreach (var (name, folder) in new[] { ("VIXEN_CACHE_DIR", "cache"), ("VIXEN_SHARED_CACHE_DIR", "shared-cache") })
            {
                string path = Path.Combine(captureRoot, folder);
                if (Directory.Exists(path)) Directory.Delete(path, recursive: true);
                result.Add((name, path));
                Console.WriteLine($"Isolated runtime cache: {name}={path}");
            }
        }
        return [.. result, .. Vulkan(buildDirectory, repository)];
    }

    /// <summary>The Vulkan driver, layers and libraries that this build was provisioned with.</summary>
    public static (string, string)[] Vulkan(string buildDirectory, string repository)
    {
        var cache = new CMakeCache(Path.Combine(buildDirectory, "CMakeCache.txt"));
        var result = new List<(string, string)>();
        string libraries = string.Join(':', LibraryDirectories(cache, repository).Where(Directory.Exists).Distinct()
            .Append(Text("LD_LIBRARY_PATH")).OfType<string>());
        if (libraries != "") result.Add(("LD_LIBRARY_PATH", libraries));
        // A driver or layer path inherited from the caller's shell must not replace the provisioned one.
        if (cache["VIXEN_WSL_DZN_ICD"] is { } driver) result.Add(("VK_ICD_FILENAMES", driver));
        if (cache["VIXEN_VULKAN_LAYER_PATH"] is { } layers) result.Add(("VK_LAYER_PATH", layers));
        return [.. result];
    }

    /// <summary>What the build was configured with; null when the folder is not a build or does not have the entry.</summary>
    public static string? Configured(string buildDirectory, string name) => new CMakeCache(Path.Combine(buildDirectory, "CMakeCache.txt"))[name];

    private static IEnumerable<string> LibraryDirectories(CMakeCache cache, string repository)
    {
        if (cache["VIXEN_WSL_DZN_LIBRARY_DIR"] is { } dozen) yield return dozen;
        string windowing = cache["VIXEN_WINDOWING_CACHE_DIR"] ?? Path.Combine(repository, "VIXEN", ".windowing-deps");
        string? architecture = cache["CMAKE_LIBRARY_ARCHITECTURE"] ?? FirstLine("gcc", "-print-multiarch") ?? FirstLine("uname", "-m");
        if (architecture != null) yield return Path.Combine(windowing, "usr", "lib", architecture);
        yield return Path.Combine(windowing, "usr", "lib");
        string? sdk = cache["VULKAN_PATH"];
        if (sdk == null && cache["VIXEN_VULKAN_CACHE_DIR"] is { } provisioned && cache["VIXEN_VULKAN_SDK_VERSION"] is { } version)
            sdk = Path.Combine(provisioned, version, "x86_64");
        if (sdk == null) yield break;
        yield return Path.Combine(sdk, "lib", "VulkanLoader", "lib");
        yield return Path.Combine(sdk, "lib");
    }

    /// <summary>
    /// The X display: a private one from tools/private-x11-display.sh is host:N plus XAUTHORITY, the shared WSLg one a socket.
    /// </summary>
    private static string Display()
    {
        string display = Text("DISPLAY") ?? ":0";
        int colon = display.IndexOf(':');
        string number = display[(colon + 1)..].Split('.')[0];
        if (colon < 0 || number == "" || !number.All(char.IsAsciiDigit)) throw new UsageException($"DISPLAY={display} is not a valid X11 display");
        if (colon == 0 && !File.Exists("/tmp/.X11-unix/X" + number)) throw new UsageException($"No local X11 socket is available for DISPLAY={display}");
        return display;
    }

    private static string? Text(string name) => Environment.GetEnvironmentVariable(name) is { Length: > 0 } value ? value : null;

    private static string? FirstLine(string program, string argument)
    {
        try
        {
            using var process = Process.Start(new ProcessStartInfo(program, argument) { RedirectStandardOutput = true, RedirectStandardError = true })!;
            string? line = process.StandardOutput.ReadLine();
            process.WaitForExit();
            return process.ExitCode == 0 && line is { Length: > 0 } ? line : null;
        }
        catch (System.ComponentModel.Win32Exception) { return null; }   // the program is not installed
    }

    /// <summary>The entries "NAME:TYPE=value" of a CMake cache; an absent file, entry or value reads as null.</summary>
    private sealed class CMakeCache
    {
        private readonly Dictionary<string, string> _values = [];

        public CMakeCache(string path)
        {
            if (!File.Exists(path)) return;
            foreach (string line in File.ReadLines(path))
            {
                int colon = line.IndexOf(':'), equals = line.IndexOf('=');
                if (colon > 0 && equals > colon) _values.TryAdd(line[..colon], line[(equals + 1)..]);
            }
        }

        public string? this[string name] => _values.TryGetValue(name, out string? value) && value != "" ? value : null;
    }
}

/// <summary>The caller asked for something this program cannot do; exit code 2.</summary>
internal sealed class UsageException(string message) : Exception(message);
