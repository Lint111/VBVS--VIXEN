using System.Text.Json.Nodes;

/// <summary>A window of the screen in native pixels.</summary>
internal readonly record struct Region(int X, int Y, int Width, int Height)
{
    public JsonObject Selection => new() { ["type"] = "screenRect", ["x"] = X, ["y"] = Y, ["width"] = Width, ["height"] = Height };
    public override string ToString() => $"{X},{Y},{Width},{Height}";
}

/// <summary>
/// The pictures of consecutive frames, averaged over blocks of 4x4 pixels: a long compile takes thousands of frames, and
/// the whole pictures would not fit in memory. Requests for the next frames are always waiting in the editor, because an
/// answer arrives after the following frame has begun.
/// </summary>
internal sealed class PictureSeries
{
    private const int Ahead = 8, Block = 4;
    private readonly EditorChannel _channel;
    private readonly Region _region;
    private readonly CancellationToken _stop;
    private readonly SortedList<long, float[]> _pictures = [];
    private readonly Signal _read = new();
    private readonly List<double> _costs = [];
    private readonly Task[] _readers;
    private long _next;
    private volatile bool _finished;

    public PictureSeries(EditorChannel channel, Region region, long firstFrame, CancellationToken stop)
    {
        (_channel, _region, _next, _stop) = (channel, region, firstFrame - 1, stop);
        _readers = [.. Enumerable.Range(0, Ahead).Select(_ => Read())];
    }

    /// <summary>Frames the editor could not copy, because its three buffers were still in use or the request came late.</summary>
    public int Missed { get; private set; }

    /// <summary>Frame-thread time of each copy, in ms.</summary>
    public IReadOnlyList<double> Costs => _costs;

    /// <summary>
    /// Waits until this many frames were read from the given one on. A busy machine leaves frames unread, so the number of
    /// frames that went by does not say it.
    /// </summary>
    public async Task Contains(int count, long firstFrame)
    {
        while (true)
        {
            Task read = _read.Next;
            lock (_pictures)
                if (_pictures.Count >= count && _pictures.Keys[_pictures.Count - count] >= firstFrame) return;
            Task first = await Task.WhenAny([.. _readers, read]);
            if (first != read) await first;   // a reader only ends here because it failed
        }
    }

    public SortedList<long, float[]> Snapshot() { lock (_pictures) return new(_pictures); }

    public Task Finish()
    {
        _finished = true;
        return Task.WhenAll(_readers);
    }

    private async Task Read()
    {
        while (!_finished)
        {
            long frame = Interlocked.Increment(ref _next);
            try
            {
                JsonNode answer = await _channel.Call("appflow.readback",
                    new JsonObject { ["format"] = "raw", ["frame"] = frame, ["selection"] = _region.Selection }, _stop);
                float[] picture = Blocks(Convert.FromBase64String((string)answer["pixelsBase64"]!), _region.Width, _region.Height);
                lock (_pictures)
                {
                    _pictures[(long)answer["frame"]!] = picture;
                    _costs.Add((double)answer["frameTimeImpactUs"]! / 1000);
                }
            }
            catch (ChannelRefusal)
            {
                lock (_pictures) ++Missed;
            }
            _read.Set();
        }
    }

    private static float[] Blocks(byte[] pixels, int width, int height)
    {
        int columns = width / Block, rows = height / Block;
        var blocks = new float[columns * rows * 3];
        for (int y = 0; y < rows * Block; ++y)
            for (int x = 0; x < columns * Block; ++x)
                for (int channel = 0; channel < 3; ++channel)
                    blocks[(y / Block * columns + x / Block) * 3 + channel] += pixels[(y * width + x) * 4 + channel] / (float)(Block * Block);
        return blocks;
    }
}
