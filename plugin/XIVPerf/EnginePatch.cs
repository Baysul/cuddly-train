using System;
using System.Collections.Generic;
using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>A patch of the game's engine. The native DLL does the work; this finds the functions and shows the state.</summary>
internal abstract class EnginePatch(IPluginLog log) : IDisposable
{
    private bool found;

    public abstract string Name { get; }
    public abstract string Command { get; }
    public abstract string Description { get; }

    /// <summary>Whether the game runs the patch now, which can differ from the setting.</summary>
    public abstract bool Enabled { get; }
    public abstract ref bool Setting(Configuration config);

    public bool Available => found || Enabled;
    public string Status { get; private set; } = "off";

    /// <summary>What the window calls the slow check against the game's own code; null if the patch has none.</summary>
    public virtual string? VerifyLabel => null;
    public virtual bool Verify { get => false; set { } }

    public abstract IEnumerable<string> Details(FrameRates rates);

    protected IPluginLog Log => log;
    protected virtual string EnabledStatus => "on";

    protected abstract int Install();
    protected abstract int Uninstall();

    /// <summary>Runs the signature scans. The patch is unavailable if one fails.</summary>
    protected void Find(Action scan)
    {
        if (Enabled)   // an earlier instance of the plugin could not remove it
            Status = EnabledStatus;
        try
        {
            scan();
            found = true;
        }
        catch (Exception e)
        {
            Status = $"unavailable: {e.Message}";
            log.Warning(e, $"{Name}: unavailable");
        }
    }

    public void SetEnabled(bool on)
    {
        if (on == Enabled || (on && !found))
            return;
        var result = on ? Install() : Uninstall();
        if (result == Native.Ok)
        {
            Status = on ? EnabledStatus : "off";
            log.Information($"{Name}: {Status}");
        }
        else
        {
            Status = Native.Describe(result);
            log.Warning($"{Name}: could not turn {(on ? "on" : "off")}: {Status}");
        }
    }

    public void Dispose() => SetEnabled(false);
}
