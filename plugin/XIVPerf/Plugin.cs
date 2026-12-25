using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Dalamud.Game.Command;
using Dalamud.Interface.Windowing;
using Dalamud.IoC;
using Dalamud.Plugin;
using Dalamud.Plugin.Services;

namespace XIVPerf;

public sealed class Plugin : IDalamudPlugin
{
    private const string Command = "/xivperf";

    [PluginService] private static IDalamudPluginInterface PluginInterface { get; set; } = null!;
    [PluginService] private static IFramework Framework { get; set; } = null!;
    [PluginService] private static ISigScanner SigScanner { get; set; } = null!;
    [PluginService] private static ICommandManager CommandManager { get; set; } = null!;
    [PluginService] private static IChatGui Chat { get; set; } = null!;
    [PluginService] private static IPluginLog Log { get; set; } = null!;

    private readonly Configuration config;
    private readonly List<EnginePatch> patches = [];
    private readonly NotifierList notifier = null!;
    private readonly WindowSystem windows = new("XIVPerf");
    private readonly MainWindow mainWindow = null!;

    internal IReadOnlyList<EnginePatch> Patches => patches;
    internal FrameRates Rates { get; } = null!;

    public Plugin()
    {
        config = PluginInterface.GetPluginConfig() as Configuration ?? new Configuration();
        Native.Load(PluginInterface.AssemblyLocation.DirectoryName!, Path.Combine(PluginInterface.ConfigDirectory.FullName, "native"));
        Log.Information($"native DLL: {Native.LoadedFrom}");
        try
        {
            Rates = new FrameRates();
            Start(new HavokChildTable(SigScanner, Log));
            Start(notifier = new NotifierList(SigScanner, Log));
            Start(new TempAllocator(SigScanner, Log));
            Start(new CommandSort(SigScanner, Log));
            Start(new BoneMatrices(SigScanner, Log));
            Start(new JobList(SigScanner, Log));

            mainWindow = new MainWindow(this);
            windows.AddWindow(mainWindow);
            PluginInterface.UiBuilder.Draw += windows.Draw;
            PluginInterface.UiBuilder.OpenMainUi += ToggleWindow;
            PluginInterface.UiBuilder.OpenConfigUi += ToggleWindow;
            CommandManager.AddHandler(Command, new CommandInfo(OnCommand) { HelpMessage = "Open the settings window." });
            Framework.Update += OnFrameworkUpdate;
        }
        catch
        {
            Dispose();   // Dalamud does not call it when the constructor throws
            throw;
        }
    }

    private void Start(EnginePatch patch)
    {
        patches.Add(patch);
        patch.SetEnabled(patch.Setting(config));
    }

    public void Dispose()
    {
        Framework.Update -= OnFrameworkUpdate;
        CommandManager.RemoveHandler(Command);
        PluginInterface.UiBuilder.Draw -= windows.Draw;
        PluginInterface.UiBuilder.OpenMainUi -= ToggleWindow;
        PluginInterface.UiBuilder.OpenConfigUi -= ToggleWindow;
        windows.RemoveAllWindows();
        foreach (var patch in Enumerable.Reverse(patches))
        {
            try
            {
                patch.Dispose();
            }
            catch (Exception e)
            {
                Log.Error(e, $"{patch.Name}: could not be removed");
            }
        }
    }

    internal void SetEnabled(EnginePatch patch, bool on)
    {
        patch.Setting(config) = on;
        PluginInterface.SavePluginConfig(config);
        patch.SetEnabled(on);
    }

    private void ToggleWindow() => mainWindow.Toggle();

    private void OnFrameworkUpdate(IFramework framework)
    {
        Native.NewFrame();
        notifier.Watch();
        Rates.CountFrame();
    }

    /// <summary>"bones off" switches a patch; "bonesverify on" switches its check.</summary>
    private void OnCommand(string command, string arguments)
    {
        var words = arguments.ToLowerInvariant().Split(' ', StringSplitOptions.RemoveEmptyEntries);
        if (words.Length == 0)
        {
            ToggleWindow();
            return;
        }
        var target = words[0] switch
        {
            "verify" => "havokverify",
            "allocator" => "alloc",
            var other => other,
        };
        var value = words.ElementAtOrDefault(1);
        if (patches.Find(p => p.Command == target) is { } patch && Parse(value, patch.Setting(config)) is { } enable)
        {
            SetEnabled(patch, enable);
            Print($"{patch.Name}: {patch.Status}{(patch.Available ? "" : " (setting saved for the next start)")}");
        }
        else if (patches.Find(p => p.VerifyLabel != null && $"{p.Command}verify" == target) is { } checkedPatch
                 && Parse(value, checkedPatch.Verify) is { } verify)
        {
            checkedPatch.Verify = verify;
            Print($"{checkedPatch.Name}: verification {(verify ? "on" : "off")}");
        }
        else
        {
            var names = string.Join('|', patches.Select(p => p.Command));
            var checks = string.Join('|', patches.Where(p => p.VerifyLabel != null).Select(p => $"{p.Command}verify"));
            Chat.PrintError($"usage: {Command} [{names}|{checks}] [on|off|toggle]", "XIVPerf");
        }
    }

    private static bool? Parse(string? word, bool current) => word switch
    {
        "on" => true,
        "off" => false,
        "toggle" or null => !current,
        _ => null,
    };

    private static void Print(string message) => Chat.Print(message, "XIVPerf");
}
