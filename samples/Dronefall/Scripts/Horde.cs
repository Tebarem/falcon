using System;
using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Dronefall;

public enum EnemyKind : byte
{
    Gnat,
    Brute,
    Spitter,
    Carrier,
}

/// <summary>What a kind of drone is: its numbers and the prefab that shows it. Range 0: it rams
/// (Damage on touch); else it keeps that far and shoots (Damage a shot, every ShotEvery ticks).</summary>
public readonly record struct EnemyType(
    string Prefab, float Speed, float Radius, float Health, int Damage, float Hover, float Mass, float Turn, int Xp,
    float Range = 0f, int ShotEvery = 0);

/// <summary>
/// The drones, as the simulation knows them: plain arrays, one slot per drone alive (0 to
/// <see cref="Count"/>), stepped once a tick in the same order on every machine. No entity, no
/// collider and no pathfinding: a drone flies at the player, keeps off its neighbours (found on a
/// grid, rebuilt each tick) and off the arena's obstacles, and hurts what it touches. Weapons ask
/// the same grid who is near (<see cref="Near"/>) and call <see cref="Hurt"/>.
/// What is drawn is HordeView's: an entity per drone, placed between the last two ticks.
/// </summary>
public static class Horde
{
    /// <summary>The slots there are, and how many the spawner fills by itself.</summary>
    public const int Max = 640, Cap = 500;

    public static readonly EnemyType[] Types =
    {
        new("Assets/Prefabs/Gnat.fprefab", Speed: 6.1f, Radius: 0.42f, Health: 10f, Damage: 6, Hover: 1.0f, Mass: 1f, Turn: 0.14f, Xp: 1),
        new("Assets/Prefabs/Brute.fprefab", Speed: 3.4f, Radius: 1.0f, Health: 90f, Damage: 18, Hover: 1.35f, Mass: 8f, Turn: 0.06f, Xp: 6),
        new("Assets/Prefabs/Spitter.fprefab", Speed: 4.2f, Radius: 0.55f, Health: 26f, Damage: 10, Hover: 1.7f, Mass: 2f, Turn: 0.1f, Xp: 3,
            Range: 13f, ShotEvery: 140),
        // The boss: it keeps its distance and launches Gnats (Simulation.Fire) in place of shots.
        new("Assets/Prefabs/Carrier.fprefab", Speed: 2.4f, Radius: 2.0f, Health: 3000f, Damage: 30, Hover: 2.6f, Mass: 80f, Turn: 0.04f, Xp: 0,
            Range: 15f, ShotEvery: 100),
    };

    public static int Count { get; private set; }

    /// <summary>How many of each kind are alive.</summary>
    public static readonly int[] Alive = new int[Types.Length];

    // Where each is, and was a tick ago (the view draws between the two).
    public static readonly float[] X = new float[Max], Y = new float[Max], Z = new float[Max];
    public static readonly float[] PrevX = new float[Max], PrevY = new float[Max], PrevZ = new float[Max];
    public static readonly float[] VelX = new float[Max], VelZ = new float[Max];
    public static readonly float[] Health = new float[Max];
    public static readonly EnemyKind[] Kind = new EnemyKind[Max];

    /// <summary>Ticks since it appeared; until it may hit again; left of its flash after a hit.</summary>
    public static readonly int[] Age = new int[Max], Cooldown = new int[Max], Flash = new int[Max];

    /// <summary>Ticks until the saws may cut it again.</summary>
    public static readonly int[] Guard = new int[Max];

    /// <summary>A number of its own for life (slots move as drones die): its view, its sway.</summary>
    public static readonly uint[] Id = new uint[Max];

    /// <summary>Called for each drone that dies (its slot, still filled): shards, effects, sound.</summary>
    public static Action<int>? Died;

    /// <summary>Called when a drone that shoots does (its slot, where the player is).</summary>
    public static Action<int, Vector3>? Fired;

    /// <summary>The view's own, kept here so they move with their slot: the entity that shows the
    /// drone (invalid until the view makes it) and where it faces.</summary>
    public static readonly Entity[] Shown = new Entity[Max];
    public static readonly float[] ShownYaw = new float[Max];

    /// <summary>Called for each slot that empties (a death, <see cref="Clear"/>): the view takes its entity back.</summary>
    public static Action<int>? Emptied;

    private const float PlayerRadius = 0.45f;
    private const int HitEvery = 45;  // ticks between a drone's hits

    private static readonly float[] s_wishX = new float[Max], s_wishZ = new float[Max];
    private static uint s_nextId;

    // The grid: 2 m cells over the terrain, each a run of slots in s_cellItems (a counting sort).
    private const float CellSize = 2f, GridHalf = 64f;
    private const int GridSide = 64;
    private static readonly int[] s_cellStart = new int[GridSide * GridSide + 1];
    private static readonly int[] s_cellItems = new int[Max], s_cellOf = new int[Max];

    public static void Clear()
    {
        for (int i = 0; i < Count; ++i)
            Emptied?.Invoke(i);
        Count = 0;
        Array.Clear(Alive);
        s_nextId = 0;
        Array.Clear(s_cellStart);
    }

    /// <summary>The first drone of a kind (its slot), or -1.</summary>
    public static int Find(EnemyKind kind)
    {
        for (int i = 0; i < Count; ++i)
            if (Kind[i] == kind && Health[i] > 0f)
                return i;
        return -1;
    }

    /// <summary>A new drone at a point; its slot, or -1 when there is no room.
    /// <paramref name="tough"/> scales its health (the later in a run, the tougher).</summary>
    public static int Spawn(EnemyKind kind, float x, float z, float tough = 1f)
    {
        if (Count >= Max)
            return -1;
        int i = Count++;
        ++Alive[(int)kind];
        ref readonly EnemyType type = ref Types[(int)kind];
        Kind[i] = kind;
        X[i] = PrevX[i] = x;
        Z[i] = PrevZ[i] = z;
        Y[i] = PrevY[i] = Arena.Height(x, z) + type.Hover;
        VelX[i] = VelZ[i] = 0f;
        Health[i] = type.Health * tough;
        Age[i] = Cooldown[i] = Flash[i] = Guard[i] = 0;
        Id[i] = ++s_nextId;
        Shown[i] = default;
        return i;
    }

    /// <summary>Takes health off a drone. It dies at the end of the tick (<see cref="Sweep"/>), so
    /// slots stay where they are while weapons go through them.</summary>
    public static void Hurt(int slot, float amount)
    {
        if (Health[slot] <= 0f)
            return;
        Health[slot] -= amount;
        Flash[slot] = 6;
    }

    /// <summary>A shove: added to its velocity (a hit's, a shockwave's).</summary>
    public static void Push(int slot, float vx, float vz)
    {
        float k = 1f / Types[(int)Kind[slot]].Mass;
        VelX[slot] += vx * k;
        VelZ[slot] += vz * k;
    }

    /// <summary>The slots of the drones within <paramref name="radius"/> of a point (their own
    /// radius counted), into <paramref name="into"/>; how many. In grid order: the same everywhere.</summary>
    public static int Near(float x, float z, float radius, Span<int> into)
    {
        int found = 0;
        float reach = radius + 2.1f;  // (the widest drone)
        int x0 = CellAt(x - reach), x1 = CellAt(x + reach), z0 = CellAt(z - reach), z1 = CellAt(z + reach);
        for (int cz = z0; cz <= z1; ++cz)
            for (int cx = x0; cx <= x1; ++cx)
            {
                int cell = cz * GridSide + cx;
                for (int k = s_cellStart[cell]; k < s_cellStart[cell + 1]; ++k)
                {
                    int j = s_cellItems[k];
                    if (Health[j] <= 0f)
                        continue;
                    float dx = X[j] - x, dz = Z[j] - z, r = radius + Types[(int)Kind[j]].Radius;
                    if (dx * dx + dz * dz > r * r)
                        continue;
                    if (found == into.Length)
                        return found;
                    into[found++] = j;
                }
            }
        return found;
    }

    private static int CellAt(float v) => Math.Clamp((int)((v + GridHalf) * (1f / CellSize)), 0, GridSide - 1);

    /// <summary>Sorts the drones into the grid's cells, by where they are now. <see cref="Step"/>
    /// does it; slots move in <see cref="Sweep"/>, so <see cref="Near"/> is for in between.</summary>
    private static void BuildGrid()
    {
        Array.Clear(s_cellStart);
        Array.Clear(s_cellFill);
        for (int i = 0; i < Count; ++i)
        {
            int cell = CellAt(Z[i]) * GridSide + CellAt(X[i]);
            s_cellOf[i] = cell;
            ++s_cellStart[cell + 1];
        }
        for (int c = 0; c < GridSide * GridSide; ++c)
            s_cellStart[c + 1] += s_cellStart[c];
        for (int i = 0; i < Count; ++i)  // (each cell lists its slots in rising order)
            s_cellItems[s_cellStart[s_cellOf[i]] + s_cellFill[s_cellOf[i]]++] = i;
    }

    private static readonly int[] s_cellFill = new int[GridSide * GridSide];

    /// <summary>One tick: every drone steers, moves and hits. The player may be null (dead: they
    /// drift on where they were going).</summary>
    public static void Step(Player? player)
    {
        BuildGrid();

        bool chase = player != null && player.Alive;
        Vector3 target = player?.Entity.Position ?? default;
        float dt = Time.TickDelta;

        // Steering, from where everyone is now (nobody has moved yet: the order doesn't matter).
        for (int i = 0; i < Count; ++i)
        {
            ref readonly EnemyType type = ref Types[(int)Kind[i]];
            float x = X[i], z = Z[i];
            float dirX = 0f, dirZ = 0f;
            if (chase)
            {
                float tx = target.X - x, tz = target.Z - z;
                float d = MathF.Sqrt(tx * tx + tz * tz);
                if (d > 1e-4f)
                {
                    dirX = tx / d;
                    dirZ = tz / d;
                }
                if (type.Range > 0f)
                {
                    // One that shoots: in to its range, back out of it when the player closes,
                    // and sideways in between (each to its own side).
                    if (d < type.Range - 2f)
                        (dirX, dirZ) = (-dirX, -dirZ);
                    else if (d < type.Range + 2f)
                    {
                        float side = (Id[i] & 1) == 0 ? 0.6f : -0.6f;
                        (dirX, dirZ) = (-dirZ * side, dirX * side);
                    }
                    if (Cooldown[i] == 0 && Age[i] > 40 && d < type.Range + 6f)
                    {
                        Cooldown[i] = type.ShotEvery;
                        Fired?.Invoke(i, target);
                    }
                }
            }
            float wishX = dirX * type.Speed, wishZ = dirZ * type.Speed;

            // Off the neighbours: pushed out of each overlap, the lighter one more.
            float pushX = 0f, pushZ = 0f;
            int cx = CellAt(x), cz = CellAt(z);
            for (int nz = Math.Max(cz - 1, 0); nz <= Math.Min(cz + 1, GridSide - 1); ++nz)
                for (int nx = Math.Max(cx - 1, 0); nx <= Math.Min(cx + 1, GridSide - 1); ++nx)
                {
                    int cell = nz * GridSide + nx;
                    for (int k = s_cellStart[cell]; k < s_cellStart[cell + 1]; ++k)
                    {
                        int j = s_cellItems[k];
                        if (j == i)
                            continue;
                        ref readonly EnemyType other = ref Types[(int)Kind[j]];
                        float ex = x - X[j], ez = z - Z[j], apart = type.Radius + other.Radius;
                        float d2 = ex * ex + ez * ez;
                        if (d2 >= apart * apart)
                            continue;
                        float share = other.Mass / (type.Mass + other.Mass);
                        if (d2 < 1e-6f)
                        {
                            // On top of each other: apart along a line of their own.
                            float side = (Id[i] > Id[j] ? 1f : -1f) * apart * share;
                            pushX += side;
                            continue;
                        }
                        float d = MathF.Sqrt(d2), w = (apart - d) / d * share;
                        pushX += ex * w;
                        pushZ += ez * w;
                    }
                }
            wishX += pushX * 9f;
            wishZ += pushZ * 9f;

            // Round the obstacles: what of its way leads into one turns along its side.
            foreach ((float ox, float oz, float or) in Arena.Obstacles)
            {
                float ex = x - ox, ez = z - oz, reach = or + type.Radius + 1.6f;
                float d2 = ex * ex + ez * ez;
                if (d2 >= reach * reach || d2 < 1e-6f)
                    continue;
                float d = MathF.Sqrt(d2), nx = ex / d, nz = ez / d;
                float into = -(wishX * nx + wishZ * nz);
                if (into <= 0f)
                    continue;
                float near = Math.Min((reach - d) * (1f / 1.6f), 1f);
                float side = -nz * dirX + nx * dirZ >= 0f ? 1f : -1f;
                wishX += (nx + -nz * side) * into * near;
                wishZ += (nz + nx * side) * into * near;
            }
            s_wishX[i] = wishX;
            s_wishZ[i] = wishZ;
        }

        // Moving.
        for (int i = 0; i < Count; ++i)
        {
            ref readonly EnemyType type = ref Types[(int)Kind[i]];
            PrevX[i] = X[i];
            PrevY[i] = Y[i];
            PrevZ[i] = Z[i];
            VelX[i] += (s_wishX[i] - VelX[i]) * type.Turn;
            VelZ[i] += (s_wishZ[i] - VelZ[i]) * type.Turn;
            float x = X[i] + VelX[i] * dt, z = Z[i] + VelZ[i] * dt;

            foreach ((float ox, float oz, float or) in Arena.Obstacles)  // never inside one
            {
                float ex = x - ox, ez = z - oz, apart = or + type.Radius;
                float d2 = ex * ex + ez * ez;
                if (d2 >= apart * apart || d2 < 1e-6f)
                    continue;
                float k = apart / MathF.Sqrt(d2);
                x = ox + ex * k;
                z = oz + ez * k;
            }
            if (chase)
            {
                // It can't fly through the player: it stops at them, and hits.
                float ex = x - target.X, ez = z - target.Z, apart = type.Radius + PlayerRadius;
                float d2 = ex * ex + ez * ez;
                float height = target.Y + 0.9f - (Y[i] - type.Hover + 0.9f);  // (a jump clears the small ones)
                if (d2 < apart * apart && MathF.Abs(height) < 1.2f + type.Radius)
                {
                    if (d2 > 1e-6f)
                    {
                        float k = apart / MathF.Sqrt(d2);
                        x = target.X + ex * k;
                        z = target.Z + ez * k;
                    }
                    if (type.Range == 0f && Cooldown[i] == 0 && Age[i] > 20 && player!.Hurt(type.Damage))
                        Cooldown[i] = HitEvery;
                }
            }
            float out2 = x * x + z * z, limit = Arena.Radius + 2f;
            if (out2 > limit * limit)
            {
                float k = limit / MathF.Sqrt(out2);
                x *= k;
                z *= k;
            }
            X[i] = x;
            Z[i] = z;
            Y[i] = Arena.Height(x, z) + type.Hover;
            ++Age[i];
            if (Cooldown[i] > 0)
                --Cooldown[i];
            if (Flash[i] > 0)
                --Flash[i];
            if (Guard[i] > 0)
                --Guard[i];
        }
    }

    /// <summary>The tick's end: the dead leave (each slot's place taken by the last one).</summary>
    public static void Sweep()
    {
        for (int i = Count - 1; i >= 0; --i)
        {
            if (Health[i] > 0f)
                continue;
            Died?.Invoke(i);
            Feedback.Add(Kind[i] switch { EnemyKind.Brute => Cue.BruteDown, EnemyKind.Spitter => Cue.SpitterDown, EnemyKind.Carrier => Cue.CarrierDown, _ => Cue.DroneDown },
                         new Vector3(X[i], Y[i], Z[i]));
            Emptied?.Invoke(i);
            --Alive[(int)Kind[i]];
            ++Run.Kills;
            int last = --Count;
            if (i == last)
                continue;
            Kind[i] = Kind[last];
            X[i] = X[last];
            Y[i] = Y[last];
            Z[i] = Z[last];
            PrevX[i] = PrevX[last];
            PrevY[i] = PrevY[last];
            PrevZ[i] = PrevZ[last];
            VelX[i] = VelX[last];
            VelZ[i] = VelZ[last];
            Health[i] = Health[last];
            Age[i] = Age[last];
            Cooldown[i] = Cooldown[last];
            Flash[i] = Flash[last];
            Guard[i] = Guard[last];
            Id[i] = Id[last];
            Shown[i] = Shown[last];
            ShownYaw[i] = ShownYaw[last];
        }
    }
}

/// <summary>
/// Sends the drones in: more of them, faster and tougher as the run goes on. They appear out of
/// sight, on a ring round the player, inside the arena.
/// </summary>
public static class Director
{
    /// <summary>Fills the arena to the cap at once (F6 while playing: for measuring).</summary>
    public static bool Fill;

    private const int MostOfAKind = 60;  // Brutes, Spitters

    /// <summary>How much tougher than at the start a drone made now is: the weapons grow, so
    /// must what they shoot at (from the second minute on, twice by the end; before that a
    /// Gnat falls to one bolt).</summary>
    public static float Toughness => 1f + Math.Max(Run.Seconds - 90f, 0f) * (1f / 390f);

    /// <summary>When the Carrier comes (seconds into the run), and whether it has.</summary>
    public const float CarrierAt = 390f;
    public static bool CarrierOut { get; private set; }

    /// <summary>For trying things out: the Carrier comes now, and near.</summary>
    public static bool CarrierCalled;

    private static float s_owed;

    public static void Reset()
    {
        s_owed = 0f;
        Fill = false;
        CarrierOut = CarrierCalled = false;
    }

    public static void Step(Player player)
    {
        float t = Run.Seconds;
        // How many there should be now: a few dozen at the start, the cap by the Carrier's time
        // (slowly at first: the first minutes are for finding one's feet).
        int wanted = Fill ? Horde.Cap : Math.Min(Horde.Cap, 16 + (int)(t * 0.8f + t * t * (1f / 500f)));
        float perSecond = Fill ? 600f : 2f + t * (1f / 14f);
        s_owed = Math.Min(s_owed + perSecond * Time.TickDelta, 40f);
        Vector3 at = player.Entity.Position;
        float brutes = t < 40f ? 0f : Math.Min(0.05f + t * (0.1f / 480f), 0.15f);
        float spitters = t < 90f ? 0f : Math.Min(0.04f + t * (0.08f / 480f), 0.12f);
        if (Fill)
            brutes = spitters = 0.1f;  // (every kind, for a look at them)
        while (s_owed >= 1f && Horde.Count < wanted)
        {
            s_owed -= 1f;
            for (int attempt = 0; attempt < 4; ++attempt)
            {
                DMath.SinCos(Dice.Range(0f, MathF.Tau), out float sin, out float cos);
                float distance = Dice.Range(24f, 34f);
                float x = at.X + cos * distance, z = at.Z + sin * distance;
                float out2 = x * x + z * z, limit = Arena.Radius - 2f;
                if (out2 > limit * limit)
                {
                    float k = limit / MathF.Sqrt(out2);
                    x *= k;
                    z *= k;
                }
                float dx = x - at.X, dz = z - at.Z;
                if (dx * dx + dz * dz < 16f * 16f)
                    continue;  // (the cliffs brought it too close: another place)
                // (the big ones last longer than the small: no more than so many at once)
                float roll = Dice.Float();
                EnemyKind kind = roll < brutes ? EnemyKind.Brute : roll < brutes + spitters ? EnemyKind.Spitter : EnemyKind.Gnat;
                if (kind != EnemyKind.Gnat && Horde.Alive[(int)kind] >= MostOfAKind)
                    kind = EnemyKind.Gnat;
                Horde.Spawn(kind, x, z, Toughness);
                break;
            }
        }
        if (Horde.Count >= wanted)
            s_owed = Math.Min(s_owed, 1f);

        // The Carrier, once: on the arena's far side from the player.
        if (!CarrierOut && (t >= CarrierAt || CarrierCalled))
        {
            CarrierOut = true;
            float d = MathF.Sqrt(at.X * at.X + at.Z * at.Z), far = CarrierCalled ? 14f : 34f;
            float bx = d > 1f ? -at.X / d : 0f, bz = d > 1f ? -at.Z / d : -1f;
            Horde.Spawn(EnemyKind.Carrier, bx * far, bz * far);
            Feedback.Add(Cue.CarrierArrives, new Vector3(bx * far, 0f, bz * far));
        }
    }
}

/// <summary>The horde on screen: an entity per drone, from a pool per kind, placed between the
/// drone's last two ticks, turned along its way and swaying.</summary>
public sealed class HordeView : GameSystem
{
    private readonly EntityPool[] _pools = new EntityPool[Horde.Types.Length];

    public override int Order => 20;

    public override void OnStart()
    {
        for (int k = 0; k < _pools.Length; ++k)
            _pools[k] = new EntityPool(Horde.Types[k].Prefab);
        Horde.Emptied = slot =>
        {
            _pools[(int)Horde.Kind[slot]].Return(Horde.Shown[slot]);
            Horde.Shown[slot] = default;
        };
    }

    public override void OnStop()
    {
        Horde.Emptied = null;  // (the engine deletes what the game made)
        Horde.Clear();
    }

    public override void OnUpdate(float dt)
    {
        float a = Blend.Alpha, time = (float)Time.Total, ease = 1f - MathF.Exp(-10f * dt);
        Vector3 player = DronefallGame.View?.Shown ?? default;
        for (int i = 0; i < Horde.Count; ++i)
        {
            int kind = (int)Horde.Kind[i];
            ref readonly EnemyType type = ref Horde.Types[kind];
            var at = new Vector3(
                Horde.PrevX[i] + (Horde.X[i] - Horde.PrevX[i]) * a,
                Horde.PrevY[i] + (Horde.Y[i] - Horde.PrevY[i]) * a,
                Horde.PrevZ[i] + (Horde.Z[i] - Horde.PrevZ[i]) * a);
            float vx = Horde.VelX[i], vz = Horde.VelZ[i], speed = MathF.Sqrt(vx * vx + vz * vz);
            // Nose along its way (one that shoots: at the player).
            float facing = type.Range > 0f ? MathF.Atan2(at.X - player.X, at.Z - player.Z) : MathF.Atan2(-vx, -vz);
            Entity e = Horde.Shown[i];
            if (!e.IsValid)
            {
                e = _pools[kind].Take(at);
                if (!e.IsValid)
                    continue;  // (its pool is full: not drawn)
                Horde.Shown[i] = e;
                Horde.ShownYaw[i] = facing;
            }
            if (speed > 0.3f || type.Range > 0f)
                Horde.ShownYaw[i] += MathF.IEEERemainder(facing - Horde.ShownYaw[i], MathF.Tau) * ease;

            // Leaning into its speed, swaying on a beat of its own; it grows in, and jolts when hit.
            float beat = time * 3.2f + Horde.Id[i] * 1.9f;
            at.Y += MathF.Sin(beat) * 0.09f;
            float size = Math.Min((Horde.Age[i] + a) * (1f / 14f), 1f) * (1f + Horde.Flash[i] * (0.02f / type.Radius));
            e.World = WorldTransform.From(
                at,
                Quaternion.CreateFromYawPitchRoll(Horde.ShownYaw[i], -Math.Min(speed / type.Speed, 1.2f) * 0.3f, MathF.Sin(beat * 0.7f) * 0.12f),
                new Vector3(size));
        }
    }
}
