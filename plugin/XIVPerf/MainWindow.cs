using Dalamud.Bindings.ImGui;
using Dalamud.Interface.Windowing;

namespace XIVPerf;

internal sealed class MainWindow : Window
{
    private readonly Plugin plugin;

    public MainWindow(Plugin plugin) : base("XIVPerf")
    {
        this.plugin = plugin;
        SizeConstraints = new WindowSizeConstraints { MinimumSize = new(380, 200) };
    }

    public override void Draw()
    {
        ImGui.TextUnformatted($"{plugin.Rates.FrameMs:0.0} ms per frame over the last second");
        foreach (var patch in plugin.Patches)
        {
            ImGui.Separator();
            ImGui.PushID(patch.Command);
            DrawPatch(patch);
            ImGui.PopID();
        }
        ImGui.Separator();
        ImGui.TextDisabled($"Native DLL: {Native.LoadedFrom}");
    }

    private void DrawPatch(EnginePatch patch)
    {
        var enabled = patch.Enabled;
        ImGui.BeginDisabled(!patch.Available);
        if (ImGui.Checkbox(patch.Name, ref enabled))
            plugin.SetEnabled(patch, enabled);
        ImGui.EndDisabled();
        ImGui.SameLine();
        ImGui.TextDisabled(patch.Status);
        ImGui.TextWrapped(patch.Description);

        if (patch.VerifyLabel is { } label)
        {
            var verify = patch.Verify;
            if (ImGui.Checkbox(label, ref verify))
                patch.Verify = verify;
        }
        foreach (var line in patch.Details(plugin.Rates))
            ImGui.TextUnformatted(line);
    }
}
