using Dalamud.Plugin.Services;

namespace XIVPerf;

/// <summary>Addresses in the running game. The scanner's own section addresses point into Dalamud's copy of it.</summary>
internal static class GameMemory
{
    public static (nint Start, nint End) Image(ISigScanner scanner) => Range(scanner, 0, scanner.Module.ModuleMemorySize);

    public static (nint Start, nint End) Text(ISigScanner scanner) =>
        Range(scanner, scanner.TextSectionOffset, scanner.TextSectionSize);

    public static (nint Start, nint End) ReadOnlyData(ISigScanner scanner) =>
        Range(scanner, scanner.RDataSectionOffset, scanner.RDataSectionSize);

    /// <summary>What an instruction refers to with the 4-byte displacement at the given offset.</summary>
    public static unsafe nint TargetOf(nint instruction, int displacementOffset)
    {
        var displacement = instruction + displacementOffset;
        return displacement + 4 + *(int*)displacement;
    }

    private static (nint Start, nint End) Range(ISigScanner scanner, long offset, int size)
    {
        var start = scanner.Module.BaseAddress + (nint)offset;
        return (start, start + size);
    }
}
