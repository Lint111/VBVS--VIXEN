using System.Net.Sockets;
using System.Text.Json;
using System.Text.Json.Nodes;

/// <summary>
/// Client of the editor's AppFlow channel: one JSON line per connection. Requests may overlap, which reading consecutive
/// frames needs; the kernel's --appflow-client-stdio sends one at a time.
/// </summary>
internal sealed class EditorChannel
{
    private readonly string _host, _token;
    private readonly int _port;
    private int _requests;

    public EditorChannel(string descriptorPath)
    {
        JsonNode descriptor = JsonNode.Parse(File.ReadAllText(descriptorPath))!;
        _host = (string)descriptor["host"]!;
        _port = (int)descriptor["port"]!;
        _token = (string)descriptor["token"]!;
    }

    public async Task<JsonNode> Call(string method, JsonObject? parameters, CancellationToken stop)
    {
        var request = new JsonObject
        {
            ["id"] = Interlocked.Increment(ref _requests), ["token"] = _token, ["method"] = method, ["params"] = parameters ?? [],
        };
        using var client = new TcpClient { NoDelay = true };
        await client.ConnectAsync(_host, _port, stop);
        await using NetworkStream stream = client.GetStream();
        await stream.WriteAsync(JsonSerializer.SerializeToUtf8Bytes(request).Append((byte)'\n').ToArray(), stop);
        using var reader = new StreamReader(stream, bufferSize: 1 << 16);
        string line = await reader.ReadLineAsync(stop) ?? throw new IOException($"the editor closed the connection of {method}");
        JsonNode reply = JsonNode.Parse(line)!;
        return (bool)reply["ok"]! ? reply["result"]! : throw new ChannelRefusal($"{method}: {(string?)reply["error"]}");
    }

    public async Task<long> Frame(CancellationToken stop) => (long)(await Call("appflow.read", null, stop))["frame"]!;

    public Task AwaitFrame(long frame, CancellationToken stop) => Call("appflow.await_frame", new JsonObject { ["afterFrame"] = frame - 1 }, stop);

    /// <summary>Waits until the renderer reports that a frame showed the latest edit.</summary>
    public async Task AwaitLivePicture(CancellationToken stop)
    {
        while (true)
        {
            JsonNode state = await Call("appflow.read", null, stop), editor = state["editor"]!;
            if ((long)editor["previewRevisionPresented"]! >= (long)editor["previewRevisionRequested"]!) return;
            await AwaitFrame((long)state["frame"]! + 8, stop);   // a read costs frame time, so not every frame
        }
    }
}

/// <summary>The editor answered a request with an error.</summary>
internal sealed class ChannelRefusal(string message) : Exception(message);

/// <summary>Wakes the code that waits for something new. Take <see cref="Next"/> before looking at the state it announces.</summary>
internal sealed class Signal
{
    private TaskCompletionSource _next = Fresh();

    public Task Next => Volatile.Read(ref _next).Task;
    public void Set() => Interlocked.Exchange(ref _next, Fresh()).SetResult();

    private static TaskCompletionSource Fresh() => new(TaskCreationOptions.RunContinuationsAsynchronously);
}
