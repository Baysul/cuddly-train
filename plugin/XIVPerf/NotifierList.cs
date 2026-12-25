using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>docs/research/engine-patches.md, "Notifier list".</summary>
internal sealed class NotifierList : EnginePatch
{
    private const string LinkSignature = "E8 ?? ?? ?? ?? 41 0F B6 C5 E9";
    private const string UnlinkSignature = "E8 ?? ?? ?? ?? 45 33 F6 48 8D 5E";
    private const int NodesCheckedPerFrame = 64;
    private const int MaxLoggedFlips = 20;
    private static readonly string[] KindNames =
        ["unrecognised", "always idle", "buffer", "index buffer", "texture", "constant buffer"];

    private nint link, unlink;
    private (nint Start, nint End) text, image;
    private ulong flipsSeen;
    private int flipsLogged;

    public NotifierList(ISigScanner scanner, IPluginLog log) : base(log) => Find(() =>
    {
        link = scanner.ScanText(LinkSignature);
        unlink = scanner.ScanText(UnlinkSignature);
        text = GameMemory.Text(scanner);
        image = GameMemory.Image(scanner);
        flipsSeen = Stats.Flips;
        log.Information($"Notifier.Link at {link:X}, Unlink at {unlink:X}; code {text.Start:X}-{text.End:X}");
    });

    public override string Name => "Notifier list";
    public override string Command => "notifier";
    public override string Description => "Stops the game from checking idle graphics resources twice every frame.";

    public override bool Enabled => Stats.Active != 0;
    public override ref bool Setting(Configuration config) => ref config.NotifierSkip;

    private static NotifierStats Stats
    {
        get
        {
            Native.GetStats(out NotifierStats stats);
            return stats;
        }
    }

    protected override string EnabledStatus
    {
        get
        {
            var stats = Stats;
            return $"on: took {stats.IdleAtEnable:N0} of {stats.ListedAtEnable:N0} nodes off the list "
                 + $"({stats.WorkingAtEnable:N0} can work, {stats.UnrecognisedAtEnable:N0} unrecognised)";
        }
    }

    protected override int Install()
    {
        var result = Native.NotifierInstall(link, unlink, text.Start, text.End, image.Start, image.End);
        if (result != Native.Ok)
            return result;
        result = Native.NotifierSetActive(true);
        var stats = Stats;
        if (stats.ListedAtEnable >= 1000 && stats.UnrecognisedAtEnable > stats.ListedAtEnable / 2)
            Log.Warning($"{Name}: most nodes are unrecognised");
        return result;
    }

    protected override int Uninstall() => Native.NotifierUninstall();

    /// <summary>Once per frame: re-checks some of the skipped nodes.</summary>
    public void Watch()
    {
        Native.NotifierWatch(NodesCheckedPerFrame);
        var stats = Stats;
        if (stats.Flips == flipsSeen)
            return;
        flipsSeen = stats.Flips;
        if (flipsLogged++ < MaxLoggedFlips)
            Log.Warning($"{Name}: node {stats.LastFlipNode:X} ({KindNames[stats.LastFlipKind]}) can work again; put back on the list");
    }

    public override IEnumerable<string> Details(FrameRates rates)
    {
        var stats = Stats;
        return
        [
            $"About {stats.Skipped:N0} off the list; new: {stats.LinksSkipped:N0} kept off, {stats.LinksPassed:N0} listed "
                + $"({rates.PerFrame(s => s.Notifier.LinksSkipped + s.Notifier.LinksPassed):0.0} per frame)",
            $"Re-checked {stats.Checked:N0}; {stats.Flips} became active and were put back, {stats.Stale} dropped",
        ];
    }
}
