using Falcon;

namespace Dronefall;

public enum RunState
{
    Title,
    Playing,
    Down,
    Won,
}

/// <summary>One run of the game: from the start until the player is down, or the time is up.
/// Counted in ticks, as everything in the simulation is.</summary>
public static class Run
{
    /// <summary>How long the arena must be held: eight minutes of ticks.</summary>
    public const int Length = 8 * 60 * 60;

    public static RunState State { get; private set; }

    /// <summary>Stopped by the player (P): the simulation waits.</summary>
    public static bool Paused;

    /// <summary>The simulation is going.</summary>
    public static bool Playing => State == RunState.Playing && !Paused;

    public static int Ticks { get; private set; }

    public static int Kills;

    public static float Seconds => Ticks * Time.TickDelta;

    public static void Start()
    {
        Ticks = 0;
        Kills = 0;
        Paused = false;
        State = RunState.Playing;
    }

    public static void End(bool won) => State = won ? RunState.Won : RunState.Down;

    public static void ToTitle()
    {
        Paused = false;
        State = RunState.Title;
    }

    internal static void Tick() => ++Ticks;
}

/// <summary>
/// The run's random numbers: each depends only on the run's seed, its tick and how many were
/// drawn before in that tick (SplitMix64, as the engine's Sim.Random; that one counts the
/// engine's ticks, which start with the game, not with the run). A run with the same seed and
/// the same input comes out the same, whenever it is started.
/// </summary>
public static class Dice
{
    /// <summary>Set before a run starts (Simulation.Begin: the clock's, or the demo's own).</summary>
    public static ulong Seed = 1;

    private static ulong s_drawn;

    internal static void StartTick() => s_drawn = 0;

    private static ulong Next()
    {
        ulong z = (Seed + 1) * 0x9E3779B97F4A7C15UL + ((ulong)Run.Ticks << 20) + s_drawn++;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9UL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBUL;
        return z ^ (z >> 31);
    }

    /// <summary>0 up to (not) 1.</summary>
    public static float Float() => (Next() >> 40) * (1f / 16777216f);

    public static float Range(float from, float to) => from + (to - from) * Float();

    /// <summary><paramref name="from"/> up to (not) <paramref name="to"/>.</summary>
    public static int Range(int from, int to) => to <= from ? from : from + (int)(Next() % (ulong)(to - from));
}
