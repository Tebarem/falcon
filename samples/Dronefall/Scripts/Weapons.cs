using System;
using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// The player's weapons. They fire by themselves, each on its own clock, at what the horde's grid
/// says is near; their numbers come from the upgrade's level (the tables below). All of it runs
/// in the tick, between the drones' step and their sweep. What is seen of it (bolts flying, saws
/// turning, lightning, shockwaves) is CombatView's: this only says what happened.
/// </summary>
public static class Weapons
{
    // Per level 1..5.
    private static readonly float[] BoltDamage = { 10f, 12f, 14f, 17f, 21f };
    private static readonly float[] BoltEvery = { 34f, 30f, 27f, 24f, 20f };  // ticks
    private static readonly int[] BoltCount = { 1, 1, 2, 2, 3 };
    private static readonly int[] BoltPierce = { 0, 1, 1, 2, 2 };

    private static readonly int[] SawBlades = { 2, 3, 3, 4, 5 };
    private static readonly float[] SawDamage = { 7f, 8f, 10f, 12f, 14f };
    private static readonly float[] SawOrbit = { 2.6f, 2.8f, 3.0f, 3.2f, 3.5f };

    private static readonly float[] ArcDamage = { 14f, 17f, 21f, 25f, 32f };
    private static readonly float[] ArcEvery = { 92f, 86f, 80f, 72f, 62f };
    private static readonly int[] ArcJumps = { 3, 4, 5, 6, 8 };

    private static readonly float[] PulseDamage = { 12f, 16f, 20f, 26f, 34f };
    private static readonly float[] PulseEvery = { 150f, 140f, 130f, 120f, 100f };
    private static readonly float[] PulseRadius = { 5f, 5.5f, 6f, 6.6f, 7.5f };

    private const float BoltSpeed = 34f, BoltRange = 24f, ArcRange = 15f, ArcJump = 7.5f, SawSpin = 0.075f;

    /// <summary>The bolts in flight. Extra: drones it may still go through; Tag: the last it hit.</summary>
    public static readonly Flock Bolts = new(96);

    /// <summary>The saws: how many, how far out, and their turn now and a tick ago (radians).</summary>
    public static int SawCount { get; private set; }
    public static float SawRadius { get; private set; }
    public static float SawAngle { get; private set; }
    public static float SawAngleBefore { get; private set; }

    /// <summary>What the view has yet to show: each lightning jump (from, to), each shockwave
    /// (its middle and radius). The view empties them.</summary>
    public static readonly List<(Vector3 From, Vector3 To)> Arcs = new();
    public static readonly List<(Vector3 At, float Radius)> Pulses = new();

    private static float s_boltWait, s_arcWait, s_pulseWait;

    public static void Reset()
    {
        Bolts.Clear();
        Arcs.Clear();
        Pulses.Clear();
        SawCount = 0;
        SawAngle = SawAngleBefore = 0f;
        s_boltWait = 20f;
        s_arcWait = s_pulseWait = 30f;
    }

    public static void Step(Player player)
    {
        Vector3 at = player.Entity.Position;
        var chest = new Vector3(at.X, at.Y + 1f, at.Z);
        float damage = Progress.Damage, haste = Progress.Haste;
        Span<int> near = stackalloc int[Horde.Max];

        // Bolt: at the nearest drones, one each.
        int level = Progress.Of(Upgrade.Bolt);
        if (level > 0 && (s_boltWait -= 1f) <= 0f)
        {
            int found = Horde.Near(at.X, at.Z, BoltRange, near);
            if (found == 0)
                s_boltWait = 0f;  // (the moment one comes in range)
            else
            {
                s_boltWait += BoltEvery[level - 1] * haste;
                Feedback.Add(Cue.Bolt, chest);
                int shots = BoltCount[level - 1];
                // The Carrier, when it is in range, takes each volley's first bolt, and that one
                // goes through whatever flies in between (or the horde would shield it for ever).
                int boss = Director.CarrierOut ? Horde.Find(EnemyKind.Carrier) : -1;
                if (boss >= 0)
                {
                    float bx = Horde.X[boss] - at.X, bz = Horde.Z[boss] - at.Z;
                    if (bx * bx + bz * bz > BoltRange * BoltRange)
                        boss = -1;
                }
                for (int k = 0; k < shots; ++k)
                {
                    int target = k == 0 && boss >= 0 ? boss : TakeNearest(near, found, at.X, at.Z);
                    if (target < 0)
                    {
                        // Fewer drones than bolts: the rest go at the first again, a little aside.
                        found = Horde.Near(at.X, at.Z, BoltRange, near);
                        target = TakeNearest(near, found, at.X, at.Z);
                    }
                    if (target < 0)
                        break;
                    var to = new Vector3(Horde.X[target] - chest.X, Horde.Y[target] - chest.Y, Horde.Z[target] - chest.Z);
                    float length = MathF.Sqrt(to.X * to.X + to.Y * to.Y + to.Z * to.Z);
                    if (length < 1e-3f)
                        continue;
                    Bolts.Add(chest, to * (BoltSpeed / length), life: 48, power: BoltDamage[level - 1] * damage,
                              extra: target == boss ? 1000 : BoltPierce[level - 1]);
                }
            }
        }
        Span<int> hit = stackalloc int[8];
        for (int i = Bolts.Count - 1; i >= 0; --i)
        {
            Bolts.Advance(i);
            bool spent = --Bolts.Life[i] <= 0 || Bolts.Y[i] < Arena.Height(Bolts.X[i], Bolts.Z[i]);
            int found = spent ? 0 : Horde.Near(Bolts.X[i], Bolts.Z[i], 0.3f, hit);
            for (int k = 0; k < found && !spent; ++k)
            {
                int j = hit[k];
                if (Horde.Id[j] == Bolts.Tag[i] || MathF.Abs(Horde.Y[j] - Bolts.Y[i]) > 1.2f + Horde.Types[(int)Horde.Kind[j]].Radius)
                    continue;
                Horde.Hurt(j, Bolts.Power[i]);
                Feedback.Add(Cue.Hit, new Vector3(Bolts.X[i], Bolts.Y[i], Bolts.Z[i]));
                Horde.Push(j, Bolts.VelX[i] * 0.08f, Bolts.VelZ[i] * 0.08f);
                Bolts.Tag[i] = Horde.Id[j];
                spent = Bolts.Extra[i]-- == 0;
            }
            if (spent)
                Bolts.RemoveAt(i);
        }

        // Orbit Saws: blades on a circle round the player; a drone is cut again after a moment.
        level = Progress.Of(Upgrade.Saws);
        SawCount = level > 0 ? SawBlades[level - 1] : 0;
        SawAngleBefore = SawAngle;
        if (level > 0)
        {
            SawRadius = SawOrbit[level - 1];
            SawAngle += SawSpin;
            if (SawAngle > MathF.Tau)
            {
                SawAngle -= MathF.Tau;
                SawAngleBefore -= MathF.Tau;
            }
            for (int b = 0; b < SawCount; ++b)
            {
                DMath.SinCos(SawAngle + b * (MathF.Tau / SawCount), out float sin, out float cos);
                float x = at.X + cos * SawRadius, z = at.Z + sin * SawRadius;
                int found = Horde.Near(x, z, 0.6f, near);
                for (int k = 0; k < found; ++k)
                {
                    int j = near[k];
                    if (Horde.Guard[j] > 0)
                        continue;
                    Horde.Hurt(j, SawDamage[level - 1] * damage);
                    Horde.Guard[j] = 14;
                    Feedback.Add(Cue.SawCut, new Vector3(Horde.X[j], Horde.Y[j], Horde.Z[j]));
                    Horde.Push(j, cos * 3f, sin * 3f);
                }
            }
        }

        // Arc: lightning into the nearest drone, jumping on to the nearest one not yet struck.
        level = Progress.Of(Upgrade.Arc);
        if (level > 0 && (s_arcWait -= 1f) <= 0f)
        {
            int found = Horde.Near(at.X, at.Z, ArcRange, near);
            int target = TakeNearest(near, found, at.X, at.Z);
            // The Carrier first, when it is near enough: lightning does not mind the crowd.
            int boss = Director.CarrierOut ? Horde.Find(EnemyKind.Carrier) : -1;
            if (boss >= 0)
            {
                float bx = Horde.X[boss] - at.X, bz = Horde.Z[boss] - at.Z;
                if (bx * bx + bz * bz < (ArcRange + 5f) * (ArcRange + 5f))
                    target = boss;
            }
            if (target < 0)
                s_arcWait = 0f;
            else
            {
                s_arcWait += ArcEvery[level - 1] * haste;
                Feedback.Add(Cue.Arc, chest);
                Span<uint> struck = stackalloc uint[9];
                int jumps = 0;
                Vector3 from = chest;
                while (target >= 0)
                {
                    var to = new Vector3(Horde.X[target], Horde.Y[target], Horde.Z[target]);
                    Arcs.Add((from, to));
                    Feedback.Add(Cue.ArcStrike, to);
                    Horde.Hurt(target, ArcDamage[level - 1] * damage);
                    struck[jumps++] = Horde.Id[target];
                    if (jumps > ArcJumps[level - 1])
                        break;
                    from = to;
                    found = Horde.Near(to.X, to.Z, ArcJump, near);
                    for (int k = 0; k < found; ++k)  // (not one it has struck)
                        if (struck[..jumps].Contains(Horde.Id[near[k]]))
                            near[k] = -1;
                    target = TakeNearest(near, found, to.X, to.Z);
                }
            }
        }

        // Pulse: everything round the player is hurt and thrown back.
        level = Progress.Of(Upgrade.Pulse);
        if (level > 0 && (s_pulseWait -= 1f) <= 0f)
        {
            float radius = PulseRadius[level - 1];
            int found = Horde.Near(at.X, at.Z, radius, near);
            if (found == 0)
                s_pulseWait = 0f;
            else
            {
                s_pulseWait += PulseEvery[level - 1] * haste;
                Pulses.Add((new Vector3(at.X, at.Y + 0.4f, at.Z), radius));
                Feedback.Add(Cue.Pulse, at);
                for (int k = 0; k < found; ++k)
                {
                    int j = near[k];
                    Horde.Hurt(j, PulseDamage[level - 1] * damage);
                    float dx = Horde.X[j] - at.X, dz = Horde.Z[j] - at.Z;
                    float d = MathF.Sqrt(dx * dx + dz * dz);
                    if (d > 1e-3f)
                        Horde.Push(j, dx / d * 11f, dz / d * 11f);
                }
            }
        }
    }

    // The nearest of the slots in `near` to a point, taken out of the list (-1: none left).
    private static int TakeNearest(Span<int> near, int count, float x, float z)
    {
        int best = -1;
        float bestD2 = float.MaxValue;
        for (int k = 0; k < count; ++k)
        {
            int j = near[k];
            if (j < 0)
                continue;
            float dx = Horde.X[j] - x, dz = Horde.Z[j] - z, d2 = dx * dx + dz * dz;
            if (d2 < bestD2)
            {
                bestD2 = d2;
                best = k;
            }
        }
        if (best < 0)
            return -1;
        int slot = near[best];
        near[best] = -1;
        return slot;
    }
}

/// <summary>
/// What lies and flies about the arena besides drones and bolts: the shards the dead leave
/// (experience: they fly to the player from close by) and the Spitters' shots.
/// </summary>
public static class Loose
{
    /// <summary>Power: the experience it is worth; Extra: 1 once it flies to the player; VelX: how fast.</summary>
    public static readonly Flock Shards = new(400);

    /// <summary>Power: its damage.</summary>
    public static readonly Flock Spits = new(128);

    private const float SpitSpeed = 11f;

    public static void Reset()
    {
        Shards.Clear();
        Spits.Clear();
    }

    /// <summary>A drone died: its shard, where it was.</summary>
    public static void Drop(int slot)
    {
        float x = Horde.X[slot], z = Horde.Z[slot], worth = Horde.Types[(int)Horde.Kind[slot]].Xp;
        if (Shards.Add(new Vector3(x, Arena.Height(x, z) + 0.45f, z), default, life: 0, power: worth) < 0)
            Shards.Power[Shards.Count - 1] += worth;  // (no room: the last one is worth more)
    }

    /// <summary>A Spitter fires at the player.</summary>
    public static void Spit(int slot, Vector3 target)
    {
        var from = new Vector3(Horde.X[slot], Horde.Y[slot], Horde.Z[slot]);
        Vector3 to = target + new Vector3(0f, 0.9f, 0f) - from;
        float length = MathF.Sqrt(to.X * to.X + to.Y * to.Y + to.Z * to.Z);
        if (length > 1e-3f)
        {
            Spits.Add(from, to * (SpitSpeed / length), life: 300, power: Horde.Types[(int)Horde.Kind[slot]].Damage);
            Feedback.Add(Cue.Spit, from);
        }
    }

    public static void Step(Player player)
    {
        Vector3 at = player.Entity.Position;
        float reach = Progress.PickupRange;
        for (int i = Shards.Count - 1; i >= 0; --i)
        {
            Shards.PrevX[i] = Shards.X[i];
            Shards.PrevY[i] = Shards.Y[i];
            Shards.PrevZ[i] = Shards.Z[i];
            float dx = at.X - Shards.X[i], dy = at.Y + 0.8f - Shards.Y[i], dz = at.Z - Shards.Z[i];
            float flat2 = dx * dx + dz * dz;
            if (Shards.Extra[i] == 0)
            {
                if (flat2 < reach * reach)
                    Shards.Extra[i] = 1;
                continue;
            }
            float d = MathF.Sqrt(flat2 + dy * dy);
            Shards.VelX[i] = Math.Min(Shards.VelX[i] + 0.9f, 26f);  // (faster and faster: it always arrives)
            float step = Shards.VelX[i] * Time.TickDelta;
            if (d <= step + 0.5f)
            {
                Progress.Gain((int)Shards.Power[i]);
                Feedback.Add(Cue.Pickup, new Vector3(Shards.X[i], Shards.Y[i], Shards.Z[i]));
                Shards.RemoveAt(i);
                continue;
            }
            Shards.X[i] += dx / d * step;
            Shards.Y[i] += dy / d * step;
            Shards.Z[i] += dz / d * step;
        }

        for (int i = Spits.Count - 1; i >= 0; --i)
        {
            Spits.Advance(i);
            float dx = Spits.X[i] - at.X, dy = Spits.Y[i] - (at.Y + 0.9f), dz = Spits.Z[i] - at.Z;
            bool gone = --Spits.Life[i] <= 0 || Spits.Y[i] < Arena.Height(Spits.X[i], Spits.Z[i]);
            if (!gone && dx * dx + dz * dz < 0.65f * 0.65f && MathF.Abs(dy) < 1.1f)
            {
                player.Hurt((int)Spits.Power[i]);
                gone = true;
            }
            if (gone)
                Spits.RemoveAt(i);
        }
    }
}

/// <summary>
/// The tick: everything in the simulation, in the one order it happens in. Nothing here reads
/// a frame's time, the screen or the keyboard (the player's controls arrive as a PlayerInput), so
/// a run can be replayed, and played over a network.
/// </summary>
public sealed class Simulation : GameSystem
{
    private static bool s_carrierDown;

    public override void OnStart()
    {
        Horde.Died = Died;
        Horde.Fired = Fire;
        Clear();
        Run.ToTitle();
    }

    private static void Died(int slot)
    {
        if (Horde.Kind[slot] == EnemyKind.Carrier)
            s_carrierDown = true;  // (the run is won: the tick's end sees to it)
        else
            Loose.Drop(slot);
    }

    // A drone that shoots does: a Spitter its shot, the Carrier three Gnats from its bays.
    private static void Fire(int slot, Vector3 target)
    {
        if (Horde.Kind[slot] != EnemyKind.Carrier)
        {
            Loose.Spit(slot, target);
            return;
        }
        float x = Horde.X[slot], z = Horde.Z[slot];
        for (int k = 0; k < 3 && Horde.Count < Horde.Max; ++k)
        {
            DMath.SinCos(Dice.Range(0f, MathF.Tau), out float sin, out float cos);
            Horde.Spawn(EnemyKind.Gnat, x + cos * 1.3f, z + sin * 1.3f, Director.Toughness);
        }
        Feedback.Add(Cue.Launch, new Vector3(x, Horde.Y[slot], z));
    }

    private static void Clear()
    {
        s_carrierDown = false;
        Horde.Clear();
        Director.Reset();
        Weapons.Reset();
        Loose.Reset();
        Progress.Reset();
        Feedback.Cues.Clear();
    }

    /// <summary>A run from the start: the first, and every one after it, in place (nothing is
    /// loaded again: the arena is cleared and the player put back).</summary>
    public static void Begin()
    {
        Dice.Seed = Demo.Seed ?? (ulong)Environment.TickCount64;
        Clear();
        DronefallGame.Player?.Reset(Arena.OnGround(0f, 0f, 0.2f));
        Run.Start();
    }

    public override void OnFixedUpdate(float dt)
    {
        Player? player = DronefallGame.Player;
        if (!Run.Playing || player == null || Progress.Choosing)
            return;  // (a level-up's choice stops the world: Player.Simulate takes the pick)
        Run.Tick();
        Dice.StartTick();
        Demo.Tick(player);
        if (!player.Alive)
        {
            Run.End(won: false);
            Feedback.Add(Cue.Down, player.Entity.Position);
            Log.Info($"Dronefall: down after {(int)Run.Seconds} s, level {Progress.Level}, {Run.Kills} kills");
            return;
        }
        if (Run.Ticks >= Run.Length)
        {
            Run.End(won: true);
            Feedback.Add(Cue.Won, player.Entity.Position);
            Log.Info($"Dronefall: the arena held, level {Progress.Level}, {Run.Kills} kills");
            return;
        }
        Director.Step(player);
        Horde.Step(player);
        Weapons.Step(player);
        Loose.Step(player);
        Horde.Sweep();
        if (s_carrierDown)
        {
            Run.End(won: true);
            Feedback.Add(Cue.Won, player.Entity.Position);
            Log.Info($"Dronefall: the Carrier is down at {(int)Run.Seconds} s, level {Progress.Level}, {Run.Kills} kills");
            return;
        }
        Progress.Offer(player);
    }

    public override void OnStop()
    {
        Horde.Died = null;
        Horde.Fired = null;
        Run.ToTitle();
    }
}
