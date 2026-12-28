using System;
using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Demolition;

/// <summary>What the blasts and the falling pieces look and sound like. Each kind of particle is one effect for
/// the whole scene: a burst asks it for some and puts them where the thing happened.</summary>
public sealed class Effects : GameSystem
{
    private const string Folder = "Assets/Effects/", Sounds = "Assets/Audio/";

    private Burst _flash = null!, _fire = null!, _sparks = null!, _smoke = null!, _dust = null!;
    private readonly Random _random = new(5);
    private int _dustLeft, _glassLeft;  // (this frame's)
    private float _bloomBefore, _exposureBefore, _skyBefore;

    public override int Order => 10;

    public override void OnStart()
    {
        _flash = new Burst(Folder + "Flash.fprefab");
        _fire = new Burst(Folder + "Fire.fprefab");
        _sparks = new Burst(Folder + "Sparks.fprefab");
        _smoke = new Burst(Folder + "Smoke.fprefab");
        _dust = new Burst(Folder + "Dust.fprefab");
        _bloomBefore = Render.Bloom;
        Render.Bloom = 0.13f;
        _exposureBefore = Render.Exposure;
        Render.Exposure = _exposureBefore + 0.75f;  // (stops)
        _skyBefore = Render.SkyIntensity;
        Render.SkyIntensity = _skyBefore * 1.8f;
    }

    public override void OnStop() => (Render.Bloom, Render.Exposure, Render.SkyIntensity) = (_bloomBefore, _exposureBefore, _skyBefore);

    public override void OnUpdate(float dt)
    {
        _dustLeft = 30;
        _glassLeft = 2;
    }

    public void Explosion(Vector3 at, float radius)
    {
        bool big = radius > 12f;
        float size = MathF.Min(radius * 0.42f, 6f);
        _flash.At(at, big ? 3 : 1, size);
        _sparks.At(at, big ? 900 : 110, big ? 2.4f : 1.1f);
        // A big one is a crowd of fireballs, not one large one.
        int balls = big ? 26 : 3;
        for (int i = 0; i < balls; ++i)
        {
            Vector3 off = new Vector3(_random.NextSingle() - 0.5f, _random.NextSingle() - 0.4f, _random.NextSingle() - 0.5f) *
                          (big ? new Vector3(22f, 20f, 14f) : new Vector3(radius * 0.6f));
            _fire.At(at + off, big ? 11 : 9, big ? 2.3f : 1.2f);
            _smoke.At(at + off, big ? 3 : 2, big ? 2.2f : 1.1f);
        }
        Audio.Play(Sounds + "Boom.fsound", at, big ? 1.2f : 0.9f, big ? 0.7f : 1.1f);
        Audio.Play(Sounds + "Crack.fsound", at, big ? 1.6f : 1f, big ? 0.7f : 1f);
        BlastCamera.Shake = MathF.Max(BlastCamera.Shake, big ? 1.6f : 0.35f);
    }

    internal void Broke(Vector3 at, bool glass, PartKind kind)
    {
        if (glass && _glassLeft-- > 0)
            Audio.Play(Sounds + "Glass.fsound", at);
        bool slab = kind is PartKind.Slab or PartKind.Ground;
        if (_dustLeft <= 0 || kind is PartKind.Thing or PartKind.Leaves)
            return;
        _dustLeft -= slab ? 3 : 1;
        _dust.At(at, slab ? 3 : 1, slab ? 1.9f : 1.2f);
    }

    /// <summary>Something hit the ground.</summary>
    public void Landed(Vector3 at, float speed)
    {
        if (_dustLeft <= 0 || _random.NextSingle() > 0.12f)
            return;
        --_dustLeft;
        _dust.At(at + new Vector3(0f, 0.5f, 0f), 1, MathF.Min(0.6f + speed * 0.08f, 2.2f));
        if (speed > 14f)
            BlastCamera.Shake = MathF.Max(BlastCamera.Shake, 0.16f);
    }

    /// <summary>One particle effect used for bursts anywhere: it never emits by itself, and its controller moves
    /// each new particle to where it was asked for before it is first drawn.</summary>
    private sealed class Burst : ParticleController
    {
        private readonly Entity _effect;
        private readonly Queue<(Vector3 At, int Count, float Size)> _asked = new();
        private (Vector3 At, int Count, float Size) _now;

        public Burst(string prefab)
        {
            _effect = Prefab.Spawn(prefab, Vector3.Zero);
            if (_effect.IsValid)
                Particles.Attach(_effect, this);
            else
                Log.Warning($"demolition: no effect {prefab}");
        }

        public void At(Vector3 at, int count, float size = 1f)
        {
            if (!_effect.IsValid)
                return;
            int made = Particles.Emit(_effect, count);  // (fewer when the effect is full)
            if (made > 0)
                _asked.Enqueue((at, made, size));
        }

        public override void OnStep(Span<Particle> particles, ReadOnlySpan<ParticleHit> hits, float dt)
        {
            // New ones are at the end, in the order they were asked for; User.W marks the placed.
            for (int i = 0; i < particles.Length; ++i)
            {
                ref Particle p = ref particles[i];
                if (p.User.W != 0f)
                    continue;
                while (_now.Count == 0 && _asked.TryDequeue(out _now)) { }
                p.User.W = 1f;
                if (_now.Count == 0)
                    continue;  // (not ours: left where it is)
                --_now.Count;
                p.Position = _now.At + p.Position * _now.Size;
                p.Velocity *= _now.Size;
                p.Size.Z *= _now.Size;
            }
        }
    }
}
