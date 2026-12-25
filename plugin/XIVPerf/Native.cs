using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;

namespace XIVPerf;

/// <summary>The exports of xivperf_native.dll (plugin/native/src).</summary>
internal static class Native
{
    public const int Ok = 0;

    private const string Dll = "xivperf_native";
    private const int ExpectedVersion = 6;

    private static nint library;

    static Native() => NativeLibrary.SetDllImportResolver(typeof(Native).Assembly, (name, _, _) => name == Dll ? library : 0);

    public static string? LoadedFrom { get; private set; }

    /// <summary>Loads a copy named after its content, because a loaded DLL must not be overwritten by a rebuild. It is
    /// never unloaded: game threads may still be in it after a patch is removed.</summary>
    public static void Load(string pluginDirectory, string copyDirectory)
    {
        var bytes = File.ReadAllBytes(Path.Combine(pluginDirectory, $"{Dll}.dll"));
        var hash = Convert.ToHexString(SHA256.HashData(bytes))[..16].ToLowerInvariant();
        var copy = Path.Combine(copyDirectory, $"{Dll}_{hash}.dll");
        if (!File.Exists(copy))
        {
            Directory.CreateDirectory(copyDirectory);
            File.WriteAllBytes($"{copy}.tmp", bytes);
            File.Move($"{copy}.tmp", copy, true);
        }
        library = NativeLibrary.Load(copy);
        LoadedFrom = copy;
        if (Version() != ExpectedVersion)
            throw new InvalidOperationException($"{copy} is version {Version()}, expected {ExpectedVersion}");
        Marshal.PrelinkAll(typeof(Native));
    }

    public static string Describe(int result) => result switch
    {
        Ok => "ok",
        -1 => "bad address",
        -2 => "the game's code is not what this patch was written for (another hook, or a game update)",
        -4 => "no free memory near the function",
        -5 => "the code could not be made writable",
        -6 => "the code changed while patching",
        -7 => "invalid state",
        -8 => "Notifier.Link and Unlink use different lists",
        -10 => "out of memory",
        -11 => "too many reloads (restart the game)",
        -12 => "this processor lacks AVX",
        _ => $"error {result}",
    };

    [DllImport(Dll, EntryPoint = "xp_version")] private static extern int Version();
    [DllImport(Dll, EntryPoint = "xp_new_frame")] public static extern void NewFrame();

    [DllImport(Dll, EntryPoint = "xp_havok_install")] public static extern int HavokInstall(nint access);
    [DllImport(Dll, EntryPoint = "xp_havok_uninstall")] public static extern int HavokUninstall();
    [DllImport(Dll, EntryPoint = "xp_havok_set_verify")] public static extern void HavokSetVerify(bool on);
    [DllImport(Dll, EntryPoint = "xp_get_stats")] public static extern void GetStats(out HavokStats stats);

    [DllImport(Dll, EntryPoint = "xp_notifier_install")]
    public static extern int NotifierInstall(nint link, nint unlink, nint textStart, nint textEnd, nint imageStart, nint imageEnd);
    [DllImport(Dll, EntryPoint = "xp_notifier_uninstall")] public static extern int NotifierUninstall();
    [DllImport(Dll, EntryPoint = "xp_notifier_set_active")] public static extern int NotifierSetActive(bool on);
    [DllImport(Dll, EntryPoint = "xp_notifier_watch")] public static extern void NotifierWatch(int count);
    [DllImport(Dll, EntryPoint = "xp_notifier_get_stats")] public static extern void GetStats(out NotifierStats stats);

    [DllImport(Dll, EntryPoint = "xp_alloc_install")]
    public static extern int AllocatorInstall(nint allocator, nint hybridVtable, nint heapVtable, nint poolVtable, nint textStart, nint textEnd);
    [DllImport(Dll, EntryPoint = "xp_alloc_uninstall")] public static extern int AllocatorUninstall();
    [DllImport(Dll, EntryPoint = "xp_alloc_set_active")] public static extern int AllocatorSetActive(bool on);
    [DllImport(Dll, EntryPoint = "xp_alloc_get_stats")] public static extern void GetStats(out AllocatorStats stats);

    [DllImport(Dll, EntryPoint = "xp_sort_install")] public static extern int SortInstall(nint deviceGather, nint contextGather);
    [DllImport(Dll, EntryPoint = "xp_sort_uninstall")] public static extern int SortUninstall();
    [DllImport(Dll, EntryPoint = "xp_sort_set_verify")] public static extern void SortSetVerify(bool on);
    [DllImport(Dll, EntryPoint = "xp_sort_get_stats")] public static extern void GetStats(out SortStats stats);

    [DllImport(Dll, EntryPoint = "xp_bones_install")] public static extern int BonesInstall(nint upload, nint rdataStart, nint rdataEnd);
    [DllImport(Dll, EntryPoint = "xp_bones_uninstall")] public static extern int BonesUninstall();
    [DllImport(Dll, EntryPoint = "xp_bones_set_verify")] public static extern void BonesSetVerify(bool on);
    [DllImport(Dll, EntryPoint = "xp_bones_get_stats")] public static extern void GetStats(out BoneStats stats);

    [DllImport(Dll, EntryPoint = "xp_exec_install")] public static extern int JobsInstall(nint executeJobList);
    [DllImport(Dll, EntryPoint = "xp_exec_uninstall")] public static extern int JobsUninstall();
    [DllImport(Dll, EntryPoint = "xp_exec_get_stats")] public static extern void GetStats(out JobStats stats);
}

// The layouts of plugin/native/src/xivperf.h.

internal struct HavokStats
{
    public ulong Fast, Fallback, Propagate, Verified, Mismatches, Tables, Rebuilds, Bytes, Evictions;
    public int Installed, Verify, LastError, Version;
}

internal struct NotifierStats
{
    public ulong LinksSkipped, LinksPassed, Checked, Flips, Stale, LastFlipNode;
    public int Skipped, ListedAtEnable, IdleAtEnable, WorkingAtEnable, UnrecognisedAtEnable;
    public int Installed, Active, LastError, LastFlipKind, Reserved;
}

internal struct AllocatorStats
{
    public ulong FastAllocs, FastFrees, FallbackAllocs, FallbackFrees, CentralHits, CentralMisses, ArenaFull, Corrupt;
    public long LiveBlocks, LiveBytes;
    public ulong CommittedBytes;
    public int SlabsUsed, SlabsMax, ActiveThreads, ExitedThreads, Installed, Active, ChainDepth, LastError;
}

internal struct SortStats
{
    public ulong Calls, Records, Passes, ExtraCopies, Small, Fallbacks, Verified, Mismatches;
    public int Installed, Verify, LastError, Version;
}

internal struct BoneStats
{
    public ulong Parts, Bones, Verified, Mismatches;
    public int Installed, Verify, LastError, Version;
}

internal struct JobStats
{
    public ulong Calls, Tasks, Helpers, CallerTasks, Fallbacks;
    public int Installed, LastError, Version, TicksPerTask;
}
