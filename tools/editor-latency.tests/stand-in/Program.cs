// Stands in for vixen_editor: the AppFlow channel, the latency trace and a picture with temporal anti-aliasing, without a GPU.
// The picture is a box whose edge moves with a 16-frame jitter, so no two neighbouring frames are equal, and 9/10 of each
// frame is history, as in the editor. An edit widens the box; the first frame that draws it comes DELAY frames after the
// one that handles it. The trace runs on its own clock: 10 ms a frame, so the expected times are exact. A frame is drawn when
// a request needs it and not before, so nothing here waits for real time or depends on the speed of the machine.
using System.Collections.Concurrent;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

const int Width = 320, Height = 240, JitterCycle = 16;
const double HistoryWeight = 0.9;
string behaviour = Environment.GetEnvironmentVariable("STAND_IN_BEHAVIOUR") ?? "";
int delay = int.Parse(Environment.GetEnvironmentVariable("STAND_IN_DELAY") ?? "3", CultureInfo.InvariantCulture);
string antiAliasing = Environment.GetEnvironmentVariable("STAND_IN_ANTI_ALIASING") ?? "taa";

if (behaviour == "crash")
{
    Console.WriteLine("the reason");
    return 7;
}
Console.WriteLine($"[INFO] [BuildRenderGraph] Anti-aliasing provider: {antiAliasing}");
ReportShader();

var listener = new TcpListener(IPAddress.Loopback, 0);
listener.Start();
var arrived = new BlockingCollection<Peer>();
_ = Accept();
string descriptor = Environment.GetEnvironmentVariable("VIXEN_APPFLOW_DESCRIPTOR")!;
File.WriteAllText(descriptor, JsonSerializer.Serialize(new
{
    protocol = "vixen-appflow-jsonl/1", transport = "tcp-loopback", host = "127.0.0.1",
    port = ((IPEndPoint)listener.LocalEndpoint).Port, token = "secret", pid = Environment.ProcessId,
}));
Console.WriteLine($"[INFO] [AppFlow/channel] descriptor={descriptor}");

bool tracing = Environment.GetEnvironmentVariable("VIXEN_EDITOR_LATENCY_TRACE") != null && behaviour != "untraced";
var peers = new List<Peer>();
var history = new double[Width * Height];
long presented = 0;              // the channel counts presented frames; the trace counts updates, which began earlier
const long TickOffset = 5;
long revision = 1, shownRevision = 1, showAt = long.MaxValue;
bool wide = false, drawnWide = false, quitting = false, dirty = false;
bool series = false;   // from the first numbered readback to the next one without a number

while (!quitting)
{
    if (!NextFrameIsNeeded())
    {
        peers.Add(arrived.Take());
        Pump((presented + TickOffset) * 10_000 - 1000, presented + TickOffset);
        continue;
    }
    long tick = presented + TickOffset, start = tick * 10_000;
    Trace("frame", "begin", start, tick);
    Pump(start + 100, tick);
    if (dirty)
    {
        dirty = false;
        Trace("flatten", "begin", start + 500, tick);
        Trace("flatten", "end", start + 700, tick);
        showAt = presented + 1 + delay;
        ReportShader();
    }
    if (presented + 1 >= showAt)
    {
        showAt = long.MaxValue;
        drawnWide = wide;
        shownRevision = revision;
    }
    Trace("render", "begin", start + 1000);
    Trace("compile", "begin", start + 2000);
    Trace("compile", "end", start + 4000);
    Render(presented + 1);
    Trace("render", "end", start + 6000);
    Trace("frame", "end", start + 6500, tick);
    ++presented;
    Pump(start + 9000, tick + 1);
}
File.Delete(descriptor);
return 0;

async Task Accept()
{
    while (true) _ = Receive(await listener.AcceptTcpClientAsync());
}

async Task Receive(TcpClient client)
{
    if (await new StreamReader(client.GetStream()).ReadLineAsync() is { } line) arrived.Add(new Peer(client, JsonNode.Parse(line)!.AsObject()));
}

// Within a series the requests for the next frames arrive in any order, so each frame waits for its own.
bool NextFrameIsNeeded()
{
    long[] reads = [.. peers.Select(peer => (long?)peer.Request["params"]?["frame"]).OfType<long>()];
    return reads.Contains(presented + 1) || !series && peers.Count > 0;
}

void ReportShader() => Console.Error.WriteLine("[PREP_SPLICE] consumer=BodyInstanceRayMarch recipes=1 material=1 tape_axis=1 edit_axis=1");

void Trace(string phase, string edge, long time, long? tick = null, int action = -1)
{
    if (tracing)
        Console.Error.WriteLine($"[RECIPE/latency] phase={phase} edge={edge}" + (tick is { } t ? $" tick={t} action={action}" : "") + $" wall_us={time}");
}

void Render(long frame)
{
    double edge = (drawnWide && behaviour != "unseen" ? 220 : 180) + frame % JitterCycle / (double)JitterCycle;
    double kept = antiAliasing == "taa" && frame > 1 ? HistoryWeight : 0;
    for (int y = 0; y < Height; ++y)
        for (int x = 0; x < Width; ++x)
        {
            double covered = x < 100 || y is < 60 or >= 180 ? 0 : Math.Clamp(edge - x, 0, 1);
            history[y * Width + x] = kept * history[y * Width + x] + (1 - kept) * (40 + 160 * covered);
        }
}

void Pump(long time, long tick)
{
    while (arrived.TryTake(out Peer? next)) peers.Add(next);
    foreach (Peer peer in peers.ToArray())
    {
        JsonNode? result = Answer(peer.Request, time, tick, out string? error);
        if (result == null && error == null) continue;
        var reply = new JsonObject { ["id"] = peer.Request["id"]!.DeepClone(), ["ok"] = error == null };
        if (error == null) reply["result"] = result; else reply["error"] = error;
        peer.Client.GetStream().Write(Encoding.UTF8.GetBytes(reply.ToJsonString() + "\n"));
        peer.Client.Dispose();
        peers.Remove(peer);
    }
}

JsonNode? Answer(JsonObject request, long time, long tick, out string? error)
{
    error = null;
    if ((string?)request["token"] != "secret") { error = "unauthorized session token"; return null; }
    var parameters = request["params"] as JsonObject ?? [];
    switch ((string)request["method"]!)
    {
        case "appflow.read":
            return new JsonObject
            {
                ["frame"] = presented,
                ["editor"] = new JsonObject { ["previewRevisionRequested"] = revision, ["previewRevisionPresented"] = shownRevision },
            };
        case "appflow.await_frame":
            return presented > (long)parameters["afterFrame"]! ? new JsonObject { ["frame"] = presented } : null;
        case "appflow.dispatch":
            if (behaviour == "stuck")
            {
                // Tells the test that the tool now waits for an answer that never comes.
                using var test = new TcpClient("127.0.0.1", int.Parse(Environment.GetEnvironmentVariable("STAND_IN_STUCK_PORT")!, CultureInfo.InvariantCulture));
                Thread.Sleep(Timeout.Infinite);
            }
            if (behaviour == "refuse") return new JsonObject { ["dispatchResult"] = new JsonObject { ["name"] = "RejectedByState" }, ["frame"] = presented + 1 };
            Trace("dispatch", "begin", time, tick, behaviour == "touched" ? -1 : 9);
            Trace("dispatch", "end", time + 100, tick, behaviour == "touched" ? -1 : 9);
            if (behaviour == "twice")
            {
                Trace("dispatch", "begin", time + 120, tick, 9);
                Trace("dispatch", "end", time + 150, tick, 9);
            }
            wide = (string)parameters["actionId"]! != "Undo";
            ++revision;
            dirty = true;
            return new JsonObject { ["dispatchResult"] = new JsonObject { ["name"] = "Ok" }, ["frame"] = presented + 1 };
        case "appflow.readback":
            return ReadBack(parameters, out error);
        case "appflow.quit":
            quitting = true;
            if (behaviour == "unfinished") Trace("bake", "begin", time);
            series = false;
            return behaviour == "abrupt" ? null : new JsonObject { ["quitting"] = true };
        default:
            error = "unknown method";
            return null;
    }
}

JsonNode? ReadBack(JsonObject parameters, out string? error)
{
    error = null;
    long target = parameters["frame"] is { } frame ? (long)frame : presented;
    if (target > presented) return null;
    series = parameters["frame"] != null;
    if (target < presented) { error = "requested frame has already passed"; return null; }
    if (series && behaviour == "busy" && presented % 7 != 0) { error = "all asynchronous readback ring slots are still in flight"; return null; }
    var selection = parameters["selection"]!.AsObject();
    var (x, y, width, height) = (string)selection["type"]! switch
    {
        "screenRect" => ((int)selection["x"]!, (int)selection["y"]!, (int)selection["width"]!, (int)selection["height"]!),
        "sceneInstance" => (90, 50, 150, 140),
        _ => (0, 0, Width, Height),
    };
    var pixels = new byte[width * height * 4];
    for (int i = 0; i < width * height; ++i)
    {
        byte value = (byte)Math.Round(history[(y + i / width) * Width + x + i % width]);
        pixels[i * 4] = pixels[i * 4 + 1] = pixels[i * 4 + 2] = value;
        pixels[i * 4 + 3] = 255;
    }
    return new JsonObject
    {
        ["frame"] = presented, ["x"] = x, ["y"] = y, ["width"] = width, ["height"] = height, ["nativeWidth"] = Width, ["nativeHeight"] = Height,
        ["pixelsBase64"] = Convert.ToBase64String(pixels), ["frameTimeImpactUs"] = 250,
    };
}

internal sealed record Peer(TcpClient Client, JsonObject Request);
