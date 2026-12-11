using System;
using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// What a tick's events look and sound like: bursts of particles, scorch marks, sounds and the
/// camera's shake, from the cues the simulation left (Feedback). None of it goes back into the
/// simulation. Each kind of particle is one effect for the whole arena: a burst asks it for some
/// particles and a controller moves them to where the thing happened, so a hundred explosions
/// cost no entities.
/// </summary>
public sealed class Effects : GameSystem
{
    private const string Folder = "Assets/Effects/", Sounds = "Assets/Audio/";
    private const float BloomInPlay = 0.09f;

    private Burst _sparks = null!, _flash = null!, _smoke = null!, _glint = null!, _zap = null!;
    private SoundHandle _hum, _music;
    private readonly Random _random = new(5);  // (looks only: not the simulation's)
    private float _bloomBefore;
    private bool _started;

    public override int Order => 22;

    public override void OnStart()
    {
        _sparks = new Burst(Folder + "Sparks.fprefab");
        _flash = new Burst(Folder + "Flash.fprefab");
        _smoke = new Burst(Folder + "Smoke.fprefab");
        _glint = new Burst(Folder + "Glint.fprefab");
        _zap = new Burst(Folder + "Zap.fprefab");
        _bloomBefore = Render.Bloom;
        Render.Bloom = BloomInPlay;  // (the drones' eyes, the bolts and the sparks glow)
        _hum = Audio.Play2D(Sounds + "Hum.fsound", loop: true);
        _music = Audio.Play2D(Sounds + "Music.fsound", loop: true);
        Feedback.Cues.Clear();
        _started = true;
    }

    public override void OnStop()
    {
        if (!_started)
            return;
        _started = false;
        _hum.Stop(0.2f);
        _music.Stop(0.2f);
        Render.Bloom = _bloomBefore;
        Decals.Clear();
        Feedback.Cues.Clear();
    }

    public override void OnUpdate(float dt)
    {
        Vector3 player = DronefallGame.View?.Shown ?? default;
        Vector3 chest = player + new Vector3(0f, 1f, 0f);
        int hits = 0, blasts = 0;
        List<(Cue Cue, Vector3 At)> cues = Feedback.Cues;
        for (int i = 0; i < cues.Count; ++i)
        {
            (Cue cue, Vector3 at) = cues[i];
            switch (cue)
            {
                case Cue.DroneDown:
                case Cue.SpitterDown:
                    if (++blasts <= 10)  // (a shockwave can down thirty at once: ten are seen)
                        Blast(at, 1f, 10, 2);
                    else
                        _sparks.At(at, 4);
                    Audio.Play(Sounds + "DroneDown.fsound", at);
                    if (_random.Next(2) == 0)
                        Scorch(at, 1.3f + _random.NextSingle() * 0.9f);
                    Shake(0.22f, at, player);
                    break;
                case Cue.BruteDown:
                    Blast(at, 2.2f, 30, 7);
                    Audio.Play(Sounds + "BruteDown.fsound", at);
                    Scorch(at, 3.6f + _random.NextSingle());
                    Shake(0.75f, at, player);
                    break;
                case Cue.CarrierDown:
                    for (int k = 0; k < 6; ++k)  // (it goes up all along its width)
                    {
                        var off = new Vector3(_random.NextSingle() * 4f - 2f, _random.NextSingle() - 0.5f, _random.NextSingle() * 4f - 2f);
                        Blast(at + off, 2.4f, 30, 6);
                    }
                    Audio.Play(Sounds + "BruteDown.fsound", at, volume: 1.6f, pitch: 0.7f);
                    Scorch(at, 7f);
                    FollowCamera.Shake = 1.2f;
                    break;
                case Cue.CarrierArrives:
                    Audio.Play2D(Sounds + "Alarm.fsound");
                    break;
                case Cue.Launch:
                    Audio.Play(Sounds + "Spit.fsound", at, pitch: 0.6f);
                    _zap.At(at - new Vector3(0f, 0.6f, 0f), 10, 1.5f);
                    break;
                case Cue.Hit:
                    if (++hits <= 8)
                        _sparks.At(at, 3);
                    Audio.Play(Sounds + "Hit.fsound", at);
                    break;
                case Cue.SawCut:
                    if (++hits <= 8)
                        _sparks.At(at, 4);
                    Audio.Play(Sounds + "SawCut.fsound", at);
                    break;
                case Cue.ArcStrike:
                    _zap.At(at, 6);
                    break;
                case Cue.Bolt:
                    _zap.At(at, 4);
                    Audio.Play2D(Sounds + "Bolt.fsound");
                    break;
                case Cue.Arc:
                    Audio.Play2D(Sounds + "Arc.fsound");
                    break;
                case Cue.Pulse:
                    Audio.Play2D(Sounds + "Pulse.fsound");
                    FollowCamera.Shake = MathF.Max(FollowCamera.Shake, 0.3f);
                    break;
                case Cue.Spit:
                    Audio.Play(Sounds + "Spit.fsound", at);
                    break;
                case Cue.Hurt:
                    _sparks.At(chest, 8);
                    Audio.Play2D(Sounds + "Hurt.fsound");
                    FollowCamera.Shake = MathF.Max(FollowCamera.Shake, 0.6f);
                    break;
                case Cue.Dash:
                    _zap.At(chest, 12, 1.4f);
                    Audio.Play2D(Sounds + "Dash.fsound");
                    break;
                case Cue.Pickup:
                    _glint.At(at, 3);
                    Audio.Play2D(Sounds + "Pickup.fsound");
                    break;
                case Cue.LevelUp:
                    _glint.At(chest, 45, 1.7f);
                    Audio.Play2D(Sounds + "LevelUp.fsound");
                    break;
                case Cue.Pick:
                    Audio.Play2D(Sounds + "Pick.fsound");
                    break;
                case Cue.Down:
                    Blast(chest, 2f, 40, 8);
                    Scorch(player, 3f);
                    Audio.Play2D(Sounds + "Down.fsound");
                    FollowCamera.Shake = 1f;
                    break;
                case Cue.Won:
                    _glint.At(chest, 80, 2f);
                    Audio.Play2D(Sounds + "Won.fsound");
                    break;
            }
        }
        cues.Clear();
    }

    private void Blast(Vector3 at, float size, int sparks, int smoke)
    {
        _flash.At(at, 1, size);
        _sparks.At(at, sparks, MathF.Sqrt(size));
        _smoke.At(at, smoke, size);
    }

    // A burn on the ground below where it blew up.
    private static void Scorch(Vector3 at, float size)
    {
        var ground = new Vector3(at.X, Arena.Height(at.X, at.Z), at.Z);
        Decals.Place(Folder + "Scorch.fmat", ground, Vector3.UnitY, size, lifetime: 16f, depth: 1.2f);
    }

    // Felt less from far away.
    private static void Shake(float amount, Vector3 at, Vector3 player)
    {
        float near = 1f - Math.Clamp(Vector3.Distance(at, player) / 22f, 0f, 1f);
        FollowCamera.Shake = MathF.Max(FollowCamera.Shake, amount * near);
    }

    /// <summary>
    /// One particle effect used for bursts anywhere. The effect sits at the world's origin and
    /// never emits by itself: At asks it for particles and notes where they belong, and the
    /// controller's step, which runs before they are first drawn, moves each new one there.
    /// </summary>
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
                Log.Warning($"Dronefall: no effect {prefab}");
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
