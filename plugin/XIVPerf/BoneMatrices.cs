using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>docs/research/engine-patches.md, "Bone matrices".</summary>
internal sealed class BoneMatrices : EnginePatch
{
    private const string UploadSignature =
        "48 89 5C 24 20 55 56 41 54 41 55 41 57 48 8D AC 24 20 FF FF FF 48 81 EC E0 01 00 00 48 8B 05 ?? ?? ?? ?? "
      + "48 33 C4 48 89 45 30 0F B6 81 CC 00 00 00";

    private nint upload;
    private (nint Start, nint End) readOnlyData;

    public BoneMatrices(ISigScanner scanner, IPluginLog log) : base(log) => Find(() =>
    {
        upload = scanner.ScanText(UploadSignature);
        readOnlyData = GameMemory.ReadOnlyData(scanner);
        log.Information($"bone matrix upload at {upload:X}");
    });

    public override string Name => "Bone matrices";
    public override string Command => "bones";
    public override string Description => "Speeds up the skinning work done for every body part of every character.";
    public override string VerifyLabel => "Count and check every part against the game's own (slow)";

    public override bool Enabled => Stats.Installed != 0;
    public override bool Verify { get => Stats.Verify != 0; set => Native.BonesSetVerify(value); }
    public override ref bool Setting(Configuration config) => ref config.BoneMatrices;

    private static BoneStats Stats
    {
        get
        {
            Native.GetStats(out BoneStats stats);
            return stats;
        }
    }

    protected override int Install() => Native.BonesInstall(upload, readOnlyData.Start, readOnlyData.End);
    protected override int Uninstall() => Native.BonesUninstall();

    public override IEnumerable<string> Details(FrameRates rates)
    {
        var stats = Stats;
        return
        [
            stats.Verify != 0
                ? $"Per frame: {rates.PerFrame(s => s.Bones.Parts):N0} parts, {rates.PerFrame(s => s.Bones.Bones):N0} bones"
                : "Per frame: counted while checking",
            $"Checked {stats.Verified:N0} parts, {stats.Mismatches} disagreed",
        ];
    }
}
