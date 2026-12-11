using System;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// The game playing itself: a pilot in place of the keyboard, for showing the game off, for
/// measuring it and for its tests. F9 turns it on and off while playing; the environment variable
/// DRONEFALL_DEMO=<speed> starts a run on it at once, at that many times real time (with the
/// seed DRONEFALL_SEED, or 1; DRONEFALL_DEMO_UNTIL=<seconds> quits the game that far into the
/// run), and logs how it goes (a line every half minute of the run, with a checksum of the
/// simulation: two runs with the same seed print the same lines).
/// The pilot reads the simulation and writes a PlayerInput, as a player would: nothing else of
/// the game knows it is there.
/// </summary>
public static class Demo
{
    public static bool On;

    /// <summary>The seed of a run started from the environment (DRONEFALL_SEED, or 1); null: the clock's.</summary>
    public static ulong? Seed { get; private set; }

    private static int s_logged, s_until;
    private static bool s_wished, s_begun;

    /// <summary>Called when the game starts: the environment's wish, if any.</summary>
    public static void Start()
    {
        On = s_begun = false;
        s_logged = s_until = 0;
        string? wish = Environment.GetEnvironmentVariable("DRONEFALL_DEMO");
        s_wished = !string.IsNullOrEmpty(wish);
        Seed = null;
        if (!s_wished)
            return;
        Seed = ulong.TryParse(Environment.GetEnvironmentVariable("DRONEFALL_SEED"), out ulong seed) ? seed : 1;
        if (int.TryParse(Environment.GetEnvironmentVariable("DRONEFALL_DEMO_UNTIL"), out int until) && until > 0)
            s_until = until * 60;
        On = true;
        if (float.TryParse(wish, System.Globalization.CultureInfo.InvariantCulture, out float speed) && speed > 0f)
            Time.Scale = Math.Min(speed, 16f);
    }

    /// <summary>Each frame: the log, when a run was started from the environment.</summary>
    public static void Update()
    {
        Player? player = DronefallGame.Player;
        if (!s_wished || player == null)
            return;
        if (!s_begun)
        {
            // (the first frame: every system has started, the title is up)
            s_begun = true;
            Simulation.Begin();
            Log.Info($"Dronefall: demo at {Time.Scale:0.#} times real time");
            return;
        }
        // (a test's run: the game quits that far into it, or when it is over)
        if (s_until > 0 && (Run.Ticks >= s_until || Run.State is RunState.Down or RunState.Won) && s_logged != -2)
        {
            if (Run.State == RunState.Playing)
                Log.Info($"Dronefall: demo left at {Run.Ticks / 60} s");
            s_logged = -2;
            Falcon.Game.Quit();
        }
        else if (Run.State is RunState.Down or RunState.Won && s_logged >= 0)
        {
            s_logged = -1;
            Log.Info($"Dronefall: demo over ({(Run.State == RunState.Won ? "won" : "down")}) at tick {Run.Ticks}: level {Progress.Level}, " +
                     $"{Run.Kills} kills, checksum {Checksum(player):x16}");
        }
    }

    /// <summary>Each tick of a run started from the environment (from the simulation, so the
    /// same ticks are logged whatever the frame rate): how it stands, every half minute.</summary>
    public static void Tick(Player player)
    {
        if (s_wished && Run.Ticks % 1800 == 0)
            Log.Info($"Dronefall: demo {Run.Ticks / 60} s: level {Progress.Level}, {Run.Kills} kills, health {player.Health}/{player.MaxHealth}, " +
                     $"{Horde.Count} drones, checksum {Checksum(player):x16}");
    }

    /// <summary>The simulation's state as one number (FNV-1a over the run, the player, the
    /// upgrades and every drone).</summary>
    public static ulong Checksum(Player player)
    {
        ulong h = 14695981039346656037UL;
        void Add(uint v)
        {
            h = (h ^ v) * 1099511628211UL;
        }
        Add((uint)Run.Ticks);
        Add((uint)Run.Kills);
        Add((uint)player.Health);
        Vector3 at = player.Entity.Position;
        Add(BitConverter.SingleToUInt32Bits(at.X));
        Add(BitConverter.SingleToUInt32Bits(at.Y));
        Add(BitConverter.SingleToUInt32Bits(at.Z));
        Add((uint)Progress.Level);
        Add((uint)Progress.Xp);
        for (int u = 0; u < Progress.Kinds; ++u)
            Add((uint)Progress.Levels[u]);
        Add((uint)Horde.Count);
        for (int i = 0; i < Horde.Count; ++i)
        {
            Add(BitConverter.SingleToUInt32Bits(Horde.X[i]));
            Add(BitConverter.SingleToUInt32Bits(Horde.Z[i]));
            Add(BitConverter.SingleToUInt32Bits(Horde.Health[i]));
        }
        return h;
    }

    /// <summary>The pilot's input for this tick: away from what is close, round the arena, toward
    /// shards, a dash when cornered, and the first upgrade offered.</summary>
    public static void Pilot(Player player, ref PlayerInput input)
    {
        input = default;
        if (Progress.Choosing)
        {
            input.Choice = 1;
            return;
        }
        Vector3 at = player.Entity.Position;
        float ax = 0f, az = 0f, nearest2 = float.MaxValue;
        for (int i = 0; i < Horde.Count; ++i)
        {
            float dx = at.X - Horde.X[i], dz = at.Z - Horde.Z[i], d2 = dx * dx + dz * dz;
            float size = Horde.Types[(int)Horde.Kind[i]].Radius;
            float reach = 9f + size * 3f;
            if (d2 > reach * reach)
                continue;
            nearest2 = MathF.Min(nearest2, d2 - size * size);
            float w = (0.5f + size) / (d2 + 0.5f);
            ax += dx * w;
            az += dz * w;
        }
        for (int i = 0; i < Loose.Spits.Count; ++i)  // (out of a shot's way)
        {
            float dx = at.X - Loose.Spits.X[i], dz = at.Z - Loose.Spits.Z[i], d2 = dx * dx + dz * dz;
            if (d2 < 36f)
            {
                ax += dx * (1.5f / (d2 + 0.5f));
                az += dz * (1.5f / (d2 + 0.5f));
            }
        }
        // Round the arena, and back in from its edge.
        float r = MathF.Sqrt(at.X * at.X + at.Z * at.Z);
        if (r > 1f)
        {
            ax += -at.Z / r * 0.35f;
            az += at.X / r * 0.35f;
            if (r > 30f)
            {
                ax -= at.X / r * (r - 30f) * 0.4f;
                az -= at.Z / r * (r - 30f) * 0.4f;
            }
        }
        else
            ax += 0.35f;
        // The nearest shard lying about, when nothing presses.
        int shard = -1;
        float shard2 = 14f * 14f;
        for (int i = 0; i < Loose.Shards.Count; ++i)
        {
            float dx = Loose.Shards.X[i] - at.X, dz = Loose.Shards.Z[i] - at.Z, d2 = dx * dx + dz * dz;
            if (d2 < shard2)
            {
                shard2 = d2;
                shard = i;
            }
        }
        if (shard >= 0 && shard2 > 0.01f)
        {
            float d = MathF.Sqrt(shard2), pull = nearest2 > 16f ? 0.5f : 0.12f;
            ax += (Loose.Shards.X[shard] - at.X) / d * pull;
            az += (Loose.Shards.Z[shard] - at.Z) / d * pull;
        }
        float length = MathF.Sqrt(ax * ax + az * az);
        if (length > 1e-4f)
        {
            ax /= length;
            az /= length;
            // Round the boulders and wrecks: what of its way leads into one turns along its side
            // (as the drones do), and it is pushed off one it touches.
            foreach ((float ox, float oz, float or) in Arena.Obstacles)
            {
                float ex = at.X - ox, ez = at.Z - oz, reach = or + 2.4f;
                float d2 = ex * ex + ez * ez;
                if (d2 >= reach * reach || d2 < 1e-6f)
                    continue;
                float d = MathF.Sqrt(d2), nx = ex / d, nz = ez / d;
                float into = -(ax * nx + az * nz);
                float near = Math.Min((reach - d) * (1f / 1.6f), 1f);
                if (into > 0f)
                {
                    float side = -nz * ax + nx * az >= 0f ? 1f : -1f;
                    ax += (nx + -nz * side) * into * near;
                    az += (nz + nx * side) * into * near;
                }
                ax += nx * near * 0.3f;
                az += nz * near * 0.3f;
            }
            length = MathF.Sqrt(ax * ax + az * az);
            if (length > 1e-4f)
                input.Move = new Vector2(ax / length, az / length);
        }
        input.Dash = nearest2 < 1.4f * 1.4f ? (byte)1 : (byte)0;
    }
}
