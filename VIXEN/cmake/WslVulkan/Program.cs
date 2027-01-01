using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text.Json;

if (args is not ([_] or [_, "--check-only"]))
{
    Console.Error.WriteLine("Usage: provision-wsl-vulkan.sh <cache-dir> [--check-only]");
    return 2;
}

var cache = Path.GetFullPath(args[0]);
var deps = Path.Combine(cache, "deps");
var lib = Path.Combine(deps, "usr/lib/x86_64-linux-gnu");
var mesa = Path.Combine(cache, "mesa");
var build = Path.Combine(mesa, "build");
const string target = "src/microsoft/vulkan/libvulkan_dzn.so";
var driver = Path.Combine(build, target);
var manifest = Path.Combine(cache, "dzn_icd.json");

try
{
    if (args.Length == 2)
    {
        CheckDriver();
        return 0;
    }

    var sdk = Environment.GetEnvironmentVariable("VIXEN_VULKAN_SDK_VERSION");
    if (string.IsNullOrEmpty(sdk))
    {
        var wsl = File.Exists("/dev/dxg") || !string.IsNullOrEmpty(Environment.GetEnvironmentVariable("WSL_INTEROP"));
        var key = $"VIXEN_VULKAN_SDK_VERSION_{(wsl ? "WSL" : "OTHER")}_DEFAULT=";
        sdk = File.ReadLines(Path.Combine(AppContext.BaseDirectory, "vulkan-sdk-settings.env"))
            .Single(line => line.StartsWith(key, StringComparison.Ordinal))[key.Length..];
    }
    Console.WriteLine($"[provision-wsl-vulkan] expected LunarG Vulkan SDK: {sdk}");

    Directory.CreateDirectory(deps);
    if (File.Exists(driver))
    {
        try
        {
            CheckDriver();
            WriteManifest();
            return 0;
        }
        catch (DllNotFoundException e)
        {
            Console.Error.WriteLine($"[provision-wsl-vulkan] repairing cached driver: {e.Message}");
        }
    }

    BuildDriver();
    CheckDriver();
    WriteManifest();
    return 0;
}
catch (Exception e)
{
    Console.Error.WriteLine($"[provision-wsl-vulkan] {e.Message}");
    return 1;
}

void CheckDriver()
{
    // dlopen reports the unresolved soname, including transitive dependencies.
    NativeLibrary.Free(NativeLibrary.Load(driver));
    Console.WriteLine($"[provision-wsl-vulkan] loaded {driver} without LD_LIBRARY_PATH");
}

void WriteManifest()
{
    var json = JsonSerializer.Serialize(new {
        file_format_version = "1.0.0", ICD = new { library_path = driver, api_version = "1.3.0" }
    }) + "\n";
    if (!File.Exists(manifest) || File.ReadAllText(manifest) != json)
        File.WriteAllText(manifest, json);
}

void BuildDriver()
{
    var configured = File.Exists(Path.Combine(build, "meson-private/coredata.dat"));
    if (!configured)
        Run("python3", "-m", "pip", "install", "--user", "--quiet", "--break-system-packages",
            "meson", "mako", "ply");

    if (!Directory.Exists(Path.Combine(deps, "usr/include")))
    {
        const string packages = """
            bison flex libdrm-dev directx-headers-dev libvulkan-dev libexpat1-dev libx11-dev
            libx11-xcb-dev libxext-dev libxcb1-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev
            libxshmfence-dev libxrandr-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-keysyms1-dev
            libxcb-image0-dev libxcb-render-util0-dev libxcb-render0-dev libxcb-shape0-dev libxcb-xfixes0-dev
            libxfixes-dev libxrender-dev
            """;
        Run("apt-get", ["download", .. packages.Split((char[]?)null, StringSplitOptions.RemoveEmptyEntries)]);
        foreach (var deb in Directory.EnumerateFiles(deps, "*.deb"))
        {
            Run("dpkg", "-x", deb, deps);
            File.Delete(deb);
        }
    }

    var userBase = Environment.GetEnvironmentVariable("PYTHONUSERBASE")
        ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local");
    Environment.SetEnvironmentVariable("PATH", $"{deps}/usr/bin:{userBase}/bin:{Environment.GetEnvironmentVariable("PATH")}");
    Environment.SetEnvironmentVariable("PKG_CONFIG_LIBDIR",
        $"{lib}/pkgconfig:{deps}/usr/share/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/share/pkgconfig");
    var libraryPath = Environment.GetEnvironmentVariable("LIBRARY_PATH");
    Environment.SetEnvironmentVariable("LIBRARY_PATH", string.IsNullOrEmpty(libraryPath) ? lib : $"{lib}:{libraryPath}");

    if (!Directory.Exists(Path.Combine(mesa, ".git")))
        Run("git", "clone", "--depth", "1", "--branch", "mesa-25.2.8", "https://gitlab.freedesktop.org/mesa/mesa.git", mesa);

    // Dozen uses Meson's cpp_LINKER even though the driver sources are C.
    var runpath = $"-Dcpp_link_args=-Wl,-rpath,{lib}";
    if (configured)
        Run("meson", "configure", build, runpath);
    else
    {
        var inc = $"-I{deps}/usr/include -I{deps}/usr/include/x86_64-linux-gnu -I{deps}/usr/include/libdrm -I/usr/include/drm";
        Run("meson", "setup", build, mesa, "-Dbuildtype=release", "-Dvulkan-drivers=microsoft-experimental",
            "-Dgallium-drivers=", "-Dglx=disabled", "-Degl=disabled", "-Dgbm=disabled", "-Dopengl=false",
            "-Dplatforms=x11", "-Dvulkan-layers=", "-Dvideo-codecs=", $"-Dc_args={inc}", $"-Dcpp_args={inc}", runpath);
    }
    Run("ninja", "-C", build, target);
}

void Run(string tool, params string[] arguments)
{
    var start = new ProcessStartInfo(tool) { WorkingDirectory = deps };
    foreach (var argument in arguments)
        start.ArgumentList.Add(argument);
    using var process = Process.Start(start) ?? throw new IOException($"Cannot start {tool}");
    process.WaitForExit();
    if (process.ExitCode != 0)
        throw new IOException($"{tool} exited with status {process.ExitCode}");
}
