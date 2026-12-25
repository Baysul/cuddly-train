using Dalamud.Configuration;

namespace XIVPerf;

public sealed class Configuration : IPluginConfiguration
{
    public int Version { get; set; } = 1;

    public bool HavokChildTable = true;
    public bool NotifierSkip = true;
    public bool TempAllocator = true;
    public bool CommandSort = true;
    public bool BoneMatrices = true;
    public bool JobList = true;
}
