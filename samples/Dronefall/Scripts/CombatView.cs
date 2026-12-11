using System;
using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// The fight on screen: bolts, the Spitters' shots, shards, the saws, lightning and shockwaves.
/// Each is a pooled copy of a one-mesh prefab, placed every frame from what the simulation says
/// (between its last two ticks). Nothing here changes the simulation.
/// </summary>
public sealed class CombatView : GameSystem
{
    private const float ArcSeconds = 0.14f, RingSeconds = 0.3f;

    private EntityPool _bolts = null!, _spits = null!, _shards = null!, _saws = null!, _beams = null!, _rings = null!;
    private readonly List<Entity> _sawShown = new();
    private readonly List<(Entity Shown, float Age)> _arcShown = new();
    private readonly List<(Entity Shown, Vector3 At, float Radius, float Age)> _ringShown = new();

    public override int Order => 21;

    public override void OnStart()
    {
        _bolts = new EntityPool("Assets/Prefabs/Bolt.fprefab");
        _spits = new EntityPool("Assets/Prefabs/Spit.fprefab");
        _shards = new EntityPool("Assets/Prefabs/Shard.fprefab");
        _saws = new EntityPool("Assets/Prefabs/Saw.fprefab");
        _beams = new EntityPool("Assets/Prefabs/Beam.fprefab");
        _rings = new EntityPool("Assets/Prefabs/Ring.fprefab");
        _sawShown.Clear();
        _arcShown.Clear();
        _ringShown.Clear();
        Follow(Weapons.Bolts, _bolts);
        Follow(Loose.Spits, _spits);
        Follow(Loose.Shards, _shards);
    }

    // A thing that goes gives its entity back to its pool.
    private static void Follow(Flock flock, EntityPool pool) => flock.Emptied = slot =>
    {
        pool.Return(flock.Shown[slot]);
        flock.Shown[slot] = default;
    };

    public override void OnStop()
    {
        foreach (Flock flock in new[] { Weapons.Bolts, Loose.Spits, Loose.Shards })
        {
            flock.Emptied = null;  // (the engine deletes what the game made)
            flock.Clear();
        }
    }

    // The entity that shows a flock's slot, made when it is first drawn.
    private static bool Shown(Flock flock, EntityPool pool, int slot, Vector3 at, out Entity e)
    {
        e = flock.Shown[slot];
        if (e.IsValid)
            return true;
        e = flock.Shown[slot] = pool.Take(at);
        return e.IsValid;
    }

    // Turned so its nose (the model's forward, -Z) points along a direction.
    private static Quaternion Along(Vector3 d) =>
        Quaternion.CreateFromYawPitchRoll(MathF.Atan2(-d.X, -d.Z), MathF.Atan2(d.Y, MathF.Sqrt(d.X * d.X + d.Z * d.Z)), 0f);

    public override void OnUpdate(float dt)
    {
        float a = Blend.Alpha, time = (float)Time.Total;

        Flock bolts = Weapons.Bolts;
        for (int i = 0; i < bolts.Count; ++i)
            if (Shown(bolts, _bolts, i, bolts.At(i, a), out Entity e))
                e.World = WorldTransform.From(bolts.At(i, a), Along(new Vector3(bolts.VelX[i], bolts.VelY[i], bolts.VelZ[i])), Vector3.One);

        Flock spits = Loose.Spits;
        for (int i = 0; i < spits.Count; ++i)
            if (Shown(spits, _spits, i, spits.At(i, a), out Entity e))
                e.World = WorldTransform.From(spits.At(i, a), Quaternion.Identity, new Vector3(1f + MathF.Sin(time * 22f + i) * 0.15f));

        // Shards stand and turn; one on its way to the player shrinks into it.
        Flock shards = Loose.Shards;
        for (int i = 0; i < shards.Count; ++i)
        {
            Vector3 at = shards.At(i, a);
            if (!Shown(shards, _shards, i, at, out Entity e))
                continue;
            float turn = time * 2.4f + shards.X[i] * 3f + shards.Z[i] * 5f;
            bool flying = shards.Extra[i] != 0;
            if (!flying)
                at.Y += MathF.Sin(turn) * 0.08f;
            float size = (flying ? 0.8f : 1f) * (shards.Power[i] > 4f ? 1.6f : shards.Power[i] > 1f ? 1.25f : 1f);
            e.World = WorldTransform.From(at, Quaternion.CreateFromAxisAngle(Vector3.UnitY, turn), new Vector3(size));
        }

        // The saws: as many as there are, round where the player is drawn.
        while (_sawShown.Count > Weapons.SawCount)
        {
            _saws.Return(_sawShown[^1]);
            _sawShown.RemoveAt(_sawShown.Count - 1);
        }
        Vector3 player = DronefallGame.View?.Shown ?? default;
        while (_sawShown.Count < Weapons.SawCount)
        {
            Entity e = _saws.Take(player);
            if (!e.IsValid)
                break;
            _sawShown.Add(e);
        }
        float orbit = Weapons.SawAngleBefore + (Weapons.SawAngle - Weapons.SawAngleBefore) * a;
        for (int b = 0; b < _sawShown.Count; ++b)
        {
            (float sin, float cos) = MathF.SinCos(orbit + b * (MathF.Tau / Weapons.SawCount));
            var at = new Vector3(player.X + cos * Weapons.SawRadius, player.Y + 1f, player.Z + sin * Weapons.SawRadius);
            Entity saw = _sawShown[b];
            saw.World = WorldTransform.From(at, Quaternion.CreateFromAxisAngle(Vector3.UnitY, -time * 19f), new Vector3(0.85f));
        }

        // Lightning: each jump as two beams through a point off its middle, thinning out.
        foreach ((Vector3 from, Vector3 to) in Weapons.Arcs)
        {
            Vector3 along = to - from;
            Vector3 middle = from + along * 0.5f + new Vector3(Jitter(), Jitter(), Jitter()) * Math.Min(along.Length() * 0.15f, 0.6f);
            Beam(from, middle);
            Beam(middle, to);
        }
        Weapons.Arcs.Clear();
        for (int i = _arcShown.Count - 1; i >= 0; --i)
        {
            (Entity e, float age) = _arcShown[i];
            age += dt;
            if (age >= ArcSeconds)
            {
                _beams.Return(e);
                _arcShown.RemoveAt(i);
                continue;
            }
            _arcShown[i] = (e, age);
            Vector3 scale = e.Scale;
            float width = 2.6f * (1f - age / ArcSeconds);
            e.World = WorldTransform.From(e.Position, e.Rotation, new Vector3(width, width, scale.Z));
        }

        // Shockwaves: a ring growing out to the pulse's radius.
        foreach ((Vector3 at, float radius) in Weapons.Pulses)
        {
            Entity e = _rings.Take(at);
            if (e.IsValid)
                _ringShown.Add((e, at, radius, 0f));
        }
        Weapons.Pulses.Clear();
        for (int i = _ringShown.Count - 1; i >= 0; --i)
        {
            (Entity e, Vector3 at, float radius, float age) = _ringShown[i];
            age += dt;
            if (age >= RingSeconds)
            {
                _rings.Return(e);
                _ringShown.RemoveAt(i);
                continue;
            }
            _ringShown[i] = (e, at, radius, age);
            float t = age / RingSeconds, r = radius * (1f - (1f - t) * (1f - t));
            e.World = WorldTransform.From(at, Quaternion.Identity, new Vector3(r, 1f + 3f * (1f - t), r));
        }
    }

    private void Beam(Vector3 from, Vector3 to)
    {
        Vector3 along = to - from;
        float length = along.Length();
        Entity e = length > 0.01f ? _beams.Take(from) : default;
        if (!e.IsValid)
            return;
        e.World = WorldTransform.From(from, Along(along), new Vector3(2.6f, 2.6f, length));
        _arcShown.Add((e, 0f));
    }

    private static float Jitter() => Random.Shared.NextSingle() * 2f - 1f;
}
