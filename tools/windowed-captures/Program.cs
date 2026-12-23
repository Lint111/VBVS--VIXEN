// The native windowed captures of the application's HUD and of the editor: runs both, then checks that every image is there.
// Started by tools/run-vixen-windowed-captures.sh, which CTest calls as vixen_wsl_capture_witness.

try
{
    if (args.Length != 6)
        throw new UsageException("Usage: tools/run-vixen-windowed-captures.sh <VIXEN-runtime-dir> <VIXEN-name> <editor-runtime-dir> <editor-name> <capture-output-dir>");
    string repository = Path.GetFullPath(args[0]);
    string runtime = Path.GetFullPath(args[1]), editorRuntime = Path.GetFullPath(args[3]);
    string application = Path.Combine(runtime, args[2]), editor = Path.Combine(editorRuntime, args[4]);
    string root = Path.GetFullPath(args[5]), hudImages = Path.Combine(root, "hud"), editorImages = Path.Combine(root, "editor");
    string build = Path.GetDirectoryName(runtime)!;

    var shading = CaptureEnvironment.HudShading();
    foreach (string executable in new[] { application, editor })
        if (!File.Exists(executable)) throw new UsageException("Capture executable is missing: " + executable);
    Directory.CreateDirectory(hudImages);
    Directory.CreateDirectory(editorImages);
    var shared = CaptureEnvironment.Shared(build, repository, root);

    string[] images =
    [
        .. new[] { 5, 45, 75 }.Select(frame => Path.Combine(hudImages, $"hud_capture_{frame}.png")),
        .. new[] { 5, 45, 75, 105 }.Select(frame => Path.Combine(editorImages, $"editor_capture_{frame}.png")),
    ];
    foreach (string image in images) File.Delete(image);   // an image of an earlier run must not pass for this one

    if (!CaptureRun.Start("HUD", runtime, Path.Combine(root, "hud.log"),
            [.. shared, .. shading, ("VIXEN_HUD_SCRIPT", "A@30,B@60"), ("VIXEN_HUD_CAPTURE_FRAMES", "5,45,75"),
             ("VIXEN_HUD_CAPTURE_DIR", hudImages), ("VIXEN_EXIT_AFTER_FRAMES", "85")],
            application))
        return 1;

    // The producer drives the editor through its AppFlow channel (R468.4) and saves, so it gets its own copy of the sample.
    string document = Path.Combine(editorImages, "sample_tri_layer.vxd");
    File.Copy(Path.Combine(repository, "VIXEN", "BuiltAssets", "documents", "sample_tri_layer.vxd"), document, overwrite: true);
    if (!CaptureRun.Start("editor", editorRuntime, Path.Combine(root, "editor.log"),
            [.. shared, ("VIXEN_EDITOR_CAPTURE_DIR", editorImages), ("VIXEN_EDITOR_TEST_CAMERA", "top-down")],
            "python3", Path.Combine(repository, "VIXEN", "tools", "editor_capture_producer.py"),
            "--editor", editor, "--document", document, "--capture-dir", editorImages))
        return 1;

    foreach (string image in images)
        if (!File.Exists(image) || new FileInfo(image).Length == 0)
        {
            Console.Error.WriteLine("Expected native capture was not produced: " + image);
            return 1;
        }
    Console.WriteLine("Native VIXEN captures written to " + root);
    return 0;
}
catch (UsageException error)
{
    Console.Error.WriteLine(error.Message);
    return 2;
}
