using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>docs/research/engine-patches.md, "Command sort".</summary>
internal sealed class CommandSort : EnginePatch
{
    private const string DeviceSignature =
        "4C 89 4C 24 20 4C 89 44 24 18 89 54 24 10 48 89 4C 24 08 48 83 EC 48 48 8B 44 24 50";
    private const string ContextSignature =
        "48 89 54 24 10 55 41 54 41 56 48 83 EC 30 41 8B C0 4D 8B F1 48 FF C0 C7 02 00 00 00 00";

    private nint device, context;

    public CommandSort(ISigScanner scanner, IPluginLog log) : base(log) => Find(() =>
    {
        device = scanner.ScanText(DeviceSignature);
        context = scanner.ScanText(ContextSignature);
        log.Information($"Device.GatherCommands at {device:X}, Context.GatherCommands at {context:X}");
    });

    public override string Name => "Command sort";
    public override string Command => "sort";
    public override string Description => "Uses a faster method to gather and sort each frame's rendering commands.";
    public override string VerifyLabel => "Check every sort against the game's own (slow)";

    public override bool Enabled => Stats.Installed != 0;
    public override bool Verify { get => Stats.Verify != 0; set => Native.SortSetVerify(value); }
    public override ref bool Setting(Configuration config) => ref config.CommandSort;

    private static SortStats Stats
    {
        get
        {
            Native.GetStats(out SortStats stats);
            return stats;
        }
    }

    protected override int Install() => Native.SortInstall(device, context);
    protected override int Uninstall() => Native.SortUninstall();

    public override IEnumerable<string> Details(FrameRates rates)
    {
        var stats = Stats;
        var radixSorted = stats.Calls - stats.Small;
        var passes = radixSorted > 0 ? (double)stats.Passes / radixSorted : 0;
        return
        [
            $"Per frame: {rates.PerFrame(s => s.Sort.Calls):0.0} lists, {rates.PerFrame(s => s.Sort.Records):N0} commands; "
                + $"{passes:0.0} passes per list, {stats.ExtraCopies:N0} extra copies, {stats.Fallbacks} to the original",
            $"Checked {stats.Verified:N0} sorts, {stats.Mismatches} disagreed",
        ];
    }
}
