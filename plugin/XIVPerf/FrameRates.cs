using System;
using System.Diagnostics;

namespace XIVPerf;

/// <summary>The native counters as averages per frame over the last second.</summary>
internal sealed class FrameRates
{
    private readonly Stopwatch clock = Stopwatch.StartNew();
    private Counters before = Counters.Read(), after = Counters.Read();
    private int frames, countedFrames = 1;

    public double FrameMs { get; private set; }

    public double PerFrame(Func<Counters, ulong> counter)
    {
        ulong start = counter(before), end = counter(after);
        return end > start ? (end - start) / (double)countedFrames : 0;   // the Havok counters can step back a little
    }

    public void CountFrame()
    {
        frames++;
        if (clock.Elapsed.TotalSeconds < 1)
            return;
        FrameMs = clock.Elapsed.TotalMilliseconds / frames;
        before = after;
        after = Counters.Read();
        countedFrames = frames;
        frames = 0;
        clock.Restart();
    }
}

internal sealed class Counters
{
    public HavokStats Havok;
    public NotifierStats Notifier;
    public AllocatorStats Allocator;
    public SortStats Sort;
    public BoneStats Bones;
    public JobStats Jobs;

    public static Counters Read()
    {
        var counters = new Counters();
        Native.GetStats(out counters.Havok);
        Native.GetStats(out counters.Notifier);
        Native.GetStats(out counters.Allocator);
        Native.GetStats(out counters.Sort);
        Native.GetStats(out counters.Bones);
        Native.GetStats(out counters.Jobs);
        return counters;
    }
}
