using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>docs/research/engine-patches.md, "Job list".</summary>
internal sealed class JobList : EnginePatch
{
    private const string ExecuteSignature = "45 85 C9 0F 84 ?? ?? ?? ?? 4C 8B DC 49 89 73 20 57 48 81 EC 00 01 00 00";

    private nint execute;

    public JobList(ISigScanner scanner, IPluginLog log) : base(log) => Find(() =>
    {
        execute = scanner.ScanText(ExecuteSignature);
        log.Information($"TaskManager.ExecuteJobList at {execute:X}");
    });

    public override string Name => "Job list";
    public override string Command => "jobs";
    public override string Description => "Shares out weapon and body shape work without making the CPU cores wait for each other.";

    public override bool Enabled => Stats.Installed != 0;
    public override ref bool Setting(Configuration config) => ref config.JobList;

    private static JobStats Stats
    {
        get
        {
            Native.GetStats(out JobStats stats);
            return stats;
        }
    }

    protected override int Install() => Native.JobsInstall(execute);
    protected override int Uninstall() => Native.JobsUninstall();

    public override IEnumerable<string> Details(FrameRates rates)
    {
        var calls = rates.PerFrame(s => s.Jobs.Calls);
        var helpers = calls > 0 ? rates.PerFrame(s => s.Jobs.Helpers) / calls : 0;
        return
        [
            $"Per frame: {rates.PerFrame(s => s.Jobs.Tasks):N0} tasks in {calls:0.0} lists, {helpers:0.0} helpers each; "
                + $"{Stats.Fallbacks} to the original",
        ];
    }
}
