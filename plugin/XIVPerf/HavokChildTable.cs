using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>docs/research/engine-patches.md, "Havok child table".</summary>
internal sealed class HavokChildTable : EnginePatch
{
    private const string AccessSignature =
        "48 8B C4 89 50 10 53 57 48 81 EC B8 00 00 00 48 89 68 18 48 8B D9 48 89 70 E8 48 8B 01 4C 63 CA 45 85 C0";

    private nint access;

    public HavokChildTable(ISigScanner scanner, IPluginLog log) : base(log) => Find(() =>
    {
        access = scanner.ScanText(AccessSignature);
        log.Information($"hkaPose::accessBoneModelSpace at {access:X}");
    });

    public override string Name => "Havok child table";
    public override string Command => "havok";
    public override string Description => "Speeds up skeleton bone lookups that posing plugins trigger every frame in crowds.";
    public override string VerifyLabel => "Check every call against the original scan (slow)";

    public override bool Enabled => Stats.Installed != 0;
    public override bool Verify { get => Stats.Verify != 0; set => Native.HavokSetVerify(value); }
    public override ref bool Setting(Configuration config) => ref config.HavokChildTable;

    private static HavokStats Stats
    {
        get
        {
            Native.GetStats(out HavokStats stats);
            return stats;
        }
    }

    protected override int Install() => Native.HavokInstall(access);
    protected override int Uninstall() => Native.HavokUninstall();

    public override IEnumerable<string> Details(FrameRates rates)
    {
        var stats = Stats;
        return
        [
            $"Per frame: {rates.PerFrame(s => s.Havok.Fast):0} calls from the table, {rates.PerFrame(s => s.Havok.Fallback):0} "
                + $"to the original, {rates.PerFrame(s => s.Havok.Propagate):0} propagating (original)",
            $"Checked {stats.Verified:N0} calls, {stats.Mismatches} disagreed",
            $"{stats.Tables} tables built, {stats.Rebuilds} rebuilt, {stats.Evictions} evicted; {stats.Bytes / 1024.0:0.0} KiB",
        ];
    }
}
