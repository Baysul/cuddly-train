using System;
using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>docs/research/engine-patches.md, "TempAllocator fast slab cache".</summary>
internal sealed class TempAllocator : EnginePatch
{
    private const string ManagerSignature = "74 12 48 8B 05 ?? ?? ?? ?? 48 8B 48 38";
    /// <summary>In AllocatorManager.Initialize, which loads both vtables.</summary>
    private const string HybridAndHeapVtableSignature =
        "48 8D 05 ?? ?? ?? ?? 48 89 03 48 8D 4B 68 48 8D 05 ?? ?? ?? ?? 48 89 43 08 33 C0 48 89 43 10";
    private const string PoolVtableSignature = "48 8D 05 ?? ?? ?? ?? 48 8B D9 48 89 01 33 C0 48 89 81";
    private const int TempAllocatorOffset = 0x10;

    private nint allocator, hybridVtable, heapVtable, poolVtable;
    private (nint Start, nint End) text;

    public TempAllocator(ISigScanner scanner, IPluginLog log) : base(log) => Find(() =>
    {
        allocator = FindAllocator(scanner);
        var vtables = scanner.ScanText(HybridAndHeapVtableSignature);
        hybridVtable = GameMemory.TargetOf(vtables, 3);
        heapVtable = GameMemory.TargetOf(vtables, 17);
        poolVtable = GameMemory.TargetOf(scanner.ScanText(PoolVtableSignature), 3);
        text = GameMemory.Text(scanner);
        log.Information($"TempAllocator at {allocator:X}; vtables hybrid {hybridVtable:X}, heap {heapVtable:X}, pool {poolVtable:X}");
    });

    public override string Name => "TempAllocator";
    public override string Command => "alloc";
    public override string Description => "Reduces thread waiting when the game allocates temporary rendering memory across CPU cores.";

    public override bool Enabled => Stats.Active != 0;
    public override ref bool Setting(Configuration config) => ref config.TempAllocator;

    private static AllocatorStats Stats
    {
        get
        {
            Native.GetStats(out AllocatorStats stats);
            return stats;
        }
    }

    private static unsafe nint FindAllocator(ISigScanner scanner)
    {
        var manager = *(nint*)GameMemory.TargetOf(scanner.ScanText(ManagerSignature), 5);
        var allocator = manager == 0 ? 0 : *(nint*)(manager + TempAllocatorOffset);
        return allocator != 0 ? allocator : throw new InvalidOperationException("the game has not created it yet");
    }

    protected override int Install()
    {
        var result = Native.AllocatorInstall(allocator, hybridVtable, heapVtable, poolVtable, text.Start, text.End);
        return result == Native.Ok ? Native.AllocatorSetActive(true) : result;
    }

    protected override int Uninstall() => Native.AllocatorUninstall();

    public override IEnumerable<string> Details(FrameRates rates)
    {
        const double MiB = 1 << 20;
        var stats = Stats;
        var refills = Math.Max(stats.CentralHits + stats.CentralMisses, 1);
        yield return $"Per frame: {rates.PerFrame(s => s.Allocator.FastAllocs):N0} fast, "
                   + $"{rates.PerFrame(s => s.Allocator.FallbackAllocs):N0} fallback "
                   + $"(live: {stats.LiveBlocks:N0} blocks, {stats.LiveBytes / MiB:0.0} MiB)";
        yield return $"Slabs: {stats.SlabsUsed:N0}/{stats.SlabsMax:N0} ({stats.CommittedBytes / MiB:0.0} MiB); "
                   + $"central hit {100.0 * stats.CentralHits / refills:0.0}%; "
                   + $"threads {stats.ActiveThreads} active, {stats.ExitedThreads} exited";
        if (stats.ArenaFull > 0 || stats.ChainDepth > 1 || stats.Corrupt > 0)
            yield return $"Arena-full fallbacks: {stats.ArenaFull:N0}; reload chain depth: {stats.ChainDepth}; "
                       + $"corrupt links dropped: {stats.Corrupt:N0}";
    }
}
