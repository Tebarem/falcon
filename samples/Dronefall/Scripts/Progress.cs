using System;
using Falcon;

namespace Dronefall;

/// <summary>What a level-up offers: the four weapons, then the passives.</summary>
public enum Upgrade
{
    Bolt,
    Saws,
    Arc,
    Pulse,
    Thrusters,
    Plating,
    Magnet,
    Overclock,
    Amplifier,
}

/// <summary>
/// The run's progression: experience from shards, levels, and the upgrades picked at each one
/// (a weapon or a passive, each to level 5). A level-up stops the world until one of three
/// offers is chosen.
/// </summary>
public static class Progress
{
    public const int MaxLevel = 5, Kinds = 9;

    /// <summary>Each upgrade's level (0: not owned).</summary>
    public static readonly int[] Levels = new int[Kinds];

    public static int Level { get; private set; }
    public static int Xp { get; private set; }

    /// <summary>What the next level costs.</summary>
    public static int XpNeeded => 4 + 3 * Level + Level * Level / 4;

    /// <summary>The offers on the table (none: the game is going).</summary>
    public static readonly Upgrade[] Choices = new Upgrade[3];
    public static int ChoiceCount { get; private set; }
    public static bool Choosing => ChoiceCount > 0;

    private static int s_pending;  // levels gained, not yet chosen for

    public static int Of(Upgrade u) => Levels[(int)u];

    // What the passives do.
    public static float Damage => 1f + 0.15f * Of(Upgrade.Amplifier);
    public static float Haste => 1f - 0.09f * Of(Upgrade.Overclock);  // (a weapon's wait, scaled)
    public static float PickupRange => 2.6f * (1f + 0.4f * Of(Upgrade.Magnet));
    public static float SpeedScale => 1f + 0.08f * Of(Upgrade.Thrusters);

    public static void Reset()
    {
        Array.Clear(Levels);
        Levels[(int)Upgrade.Bolt] = 1;
        Level = 1;
        Xp = 0;
        s_pending = 0;
        ChoiceCount = 0;
    }

    public static void Gain(int xp)
    {
        Xp += xp;
        while (Xp >= XpNeeded)
        {
            Xp -= XpNeeded;
            ++Level;
            ++s_pending;
        }
    }

    /// <summary>A tick's end: a level gained puts three offers on the table (drawn with the
    /// simulation's random numbers: the same on every machine).</summary>
    public static void Offer(Player player)
    {
        if (Choosing || s_pending == 0)
            return;
        Span<Upgrade> open = stackalloc Upgrade[Kinds];
        int count = 0;
        for (int u = 0; u < Kinds; ++u)
            if (Levels[u] < MaxLevel)
                open[count++] = (Upgrade)u;
        if (count == 0)
        {
            // Everything is at its top: a level mends instead.
            s_pending = 0;
            player.Health = Math.Min(player.Health + 25, player.MaxHealth);
            return;
        }
        ChoiceCount = Math.Min(count, Choices.Length);
        Feedback.Add(Cue.LevelUp, player.Entity.Position);
        for (int k = 0; k < ChoiceCount; ++k)
        {
            int pick = Dice.Range(k, count);
            (open[k], open[pick]) = (open[pick], open[k]);
            Choices[k] = open[k];
        }
    }

    /// <summary>Takes one of the offers (0, 1 or 2).</summary>
    public static void Choose(int index, Player player)
    {
        if (index < 0 || index >= ChoiceCount)
            return;
        Upgrade u = Choices[index];
        ++Levels[(int)u];
        ChoiceCount = 0;
        Feedback.Add(Cue.Pick, player.Entity.Position);
        --s_pending;
        if (u == Upgrade.Plating)
        {
            player.MaxHealth += 20;
            player.Health = Math.Min(player.Health + 30, player.MaxHealth);
        }
        player.SpeedScale = SpeedScale;
        Log.Info($"Dronefall: level {Level}, {Name(u)} {Of(u)}");
    }

    public static string Name(Upgrade u) => u switch
    {
        Upgrade.Bolt => "Bolt",
        Upgrade.Saws => "Orbit Saws",
        Upgrade.Arc => "Arc",
        Upgrade.Pulse => "Pulse",
        Upgrade.Thrusters => "Thrusters",
        Upgrade.Plating => "Plating",
        Upgrade.Magnet => "Magnet",
        Upgrade.Overclock => "Overclock",
        _ => "Amplifier",
    };

    /// <summary>What taking it (its first level, or its next) gives.</summary>
    public static string Describe(Upgrade u) => u switch
    {
        Upgrade.Bolt => Of(u) == 0 ? "Shoots the nearest drone" : "More damage, faster, more bolts",
        Upgrade.Saws => Of(u) == 0 ? "Blades circle you" : "More blades, wider, sharper",
        Upgrade.Arc => Of(u) == 0 ? "Lightning that jumps between drones" : "Longer chains, more damage",
        Upgrade.Pulse => Of(u) == 0 ? "A shockwave that throws drones back" : "Wider, stronger, more often",
        Upgrade.Thrusters => "Move 8% faster",
        Upgrade.Plating => "+20 health, and mends 30",
        Upgrade.Magnet => "Shards come from 40% farther",
        Upgrade.Overclock => "Weapons fire 9% sooner",
        _ => "15% more damage",
    };
}
