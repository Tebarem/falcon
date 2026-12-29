using System;
using System.Collections.Generic;
using System.Globalization;
using System.Numerics;
using System.Runtime.CompilerServices;
using Falcon;

namespace Propeller;

/// <summary>
/// A tub with a propeller in it, and a hundred objects more at each press of Space. G moves the
/// physics between the CPU and the GPU; C times both on what is in the tub.
/// PROPELLER_DEMO=&lt;objects&gt; plays it by itself: it fills up to that many, timing both on the way,
/// logs the times and quits (PROPELLER_HOLD=&lt;seconds&gt;: that long after the last of them).
/// </summary>
public sealed class PropellerGame : Game
{
    [ModuleInitializer]
    internal static void Register() => Register<PropellerGame>();

    private enum Where { Auto, Gpu, Cpu }

    private const int Batch = 100, Most = 100000;  // (project.falcon: "maxBodies")
    private const int AutoContacts = 25000;       // with fewer, the CPU is faster than the trip to the GPU
    private const int SettleSteps = 20, TimedSteps = 60;

    private static readonly Vector3[] s_colors =
    [
        new(0.90f, 0.16f, 0.12f), new(0.10f, 0.42f, 0.90f), new(0.98f, 0.72f, 0.08f),
        new(0.12f, 0.65f, 0.28f), new(0.55f, 0.22f, 0.80f), new(0.90f, 0.90f, 0.88f),
    ];

    private readonly Queue<Entity> _objects = new();
    private readonly Random _random = new(1);
    private Where _where = Where.Auto;
    private bool _hasGpu;
    private float _hold, _hudTimer;
    private PhysicsStats _shownAt;
    private double _stepMs;

    // Timing both: 0 not, 1 the CPU, 2 the GPU.
    private int _timing;
    private bool _counting;
    private PhysicsStats _from;
    private double _cpuMs;
    private double _mainMs;  // what the frames did of the steps timed, or waited for
    private uint _mainStep;
    private string _compared = "";

    private int _demo, _demoNext, _demoTimed;
    private float _demoWait, _demoHold = 2f;

    public override void OnStart()
    {
        _demo = int.TryParse(Environment.GetEnvironmentVariable("PROPELLER_DEMO"), out int n) ? Math.Clamp(n, 0, Most) : 0;
        if (float.TryParse(Environment.GetEnvironmentVariable("PROPELLER_HOLD"), CultureInfo.InvariantCulture, out float hold))
            _demoHold = Math.Max(hold, 2f);
        _demoNext = _demoHold > 2f ? _demo : Math.Min(2000, _demo);  // (to run on with all of them: timed once)
        _hasGpu = Physics.SetGpu(AutoContacts);
        Physics.SetMaxSteps(2);  // (a full tub in slow motion rather than frames that stand still)
    }

    public override void OnStop() => Hud.Clear();

    public override void OnUpdate(float dt)
    {
        if (_demo > 0)
            PlayDemo(dt);
        // Space: a hundred; held, a hundred more ten times a second.
        if (Input.Pressed(Key.Space))
        {
            Add(Batch);
            _hold = -0.25f;
        }
        else if (Input.IsDown(Key.Space) && (_hold += Math.Min(dt, 0.05f)) >= 0.1f)  // (a slow frame is no long press)
        {
            Add(Batch);
            _hold = 0f;
        }
        if (Input.Pressed(Key.R))
        {
            while (_objects.TryDequeue(out Entity e))
                if (e.IsAlive)
                    e.Destroy();
            _compared = "";
        }
        if (Rotor.Current is { } rotor)
        {
            float turn = (Input.IsDown(Key.Up) ? 1f : 0f) - (Input.IsDown(Key.Down) ? 1f : 0f);
            rotor.Speed = Math.Clamp(rotor.Speed + turn * 1.5f * dt, 0f, 6f);
        }
        if (_hasGpu && _timing == 0)
        {
            if (Input.Pressed(Key.G))
            {
                _where = (Where)(((int)_where + 1) % 3);
                Apply();
            }
            if (Input.Pressed(Key.C))
                Compare();
        }
        if (_timing != 0)
            TimeBoth();
        ShowHud(dt);
    }

    // In a spiral above the tub, falling.
    private void Add(int count)
    {
        float start = _random.NextSingle() * MathF.Tau;
        for (int i = 0; i < count; ++i)
        {
            float angle = start + i * 2.39996f, radius = 11.5f * MathF.Sqrt((i + 0.5f) / count);
            var at = new Vector3(radius * MathF.Cos(angle), 15f + _random.NextSingle() * 0.3f, radius * MathF.Sin(angle));
            float size = 0.22f + 0.13f * _random.NextSingle();
            Vector3 color = s_colors[_random.Next(s_colors.Length)];
            bool ball = (i & 1) == 0;
            Entity e = Physics.Spawn(ball ? BodyShape.Sphere : BodyShape.Box, at,
                                     ball ? new Vector3(size, 0f, 0f) : new Vector3(size, size * (0.7f + 0.6f * _random.NextSingle()), size),
                                     new Vector3(0f, -8f, 0f), color);
            _objects.Enqueue(e);
        }
        while (_objects.Count > Most)  // (the engine has made the oldest into the new ones)
            _objects.Dequeue();
    }

    private void Apply() => Physics.SetGpu(_where switch { Where.Cpu => -1, Where.Gpu => 0, _ => AutoContacts });

    private void Compare()
    {
        _timing = 1;
        _counting = false;
        _from = Physics.Stats;
        Physics.SetGpu(-1);
    }

    // Some steps to settle on each side (the first on the GPU sends it everything), then the mean of the next.
    private void TimeBoth()
    {
        PhysicsStats now = Physics.Stats;
        if (now.Steps != _mainStep)
        {
            _mainStep = now.Steps;
            _mainMs += now.MainMs;
        }
        uint steps = now.Steps - _from.Steps;
        if (!_counting)
        {
            if (steps < SettleSteps)
                return;
            _counting = true;
            _from = now;
            _mainMs = 0;
            return;
        }
        if (steps < TimedSteps)
            return;
        double ms = (now.TotalMs - _from.TotalMs) / steps;
        _from = now;
        _counting = false;
        if (_timing == 1)
        {
            _cpuMs = ms;
            _timing = 2;
            Physics.SetGpu(0);
            return;
        }
        _timing = 0;
        Apply();
        string faster = ms < _cpuMs ? $"the GPU is {Number(_cpuMs / ms, "0.0")}x as fast" : $"the CPU is {Number(ms / _cpuMs, "0.0")}x as fast";
        _compared = $"At {now.Bodies} objects, {now.Contacts} contacts:  CPU {Number(_cpuMs, "0.0")} ms   GPU {Number(ms, "0.0")} ms, {Number(_mainMs / steps, "0.0")} of them the frames'   ({faster})";
        Log.Info("propeller: " + _compared);
    }

    private void PlayDemo(float dt)
    {
        if (_timing != 0)
            return;
        if (_objects.Count < _demoNext)
        {
            if ((_demoWait += dt) >= 0.1f)
            {
                _demoWait = 0f;
                Add(Batch);
            }
            return;
        }
        // (the last ones land, or for as long as PROPELLER_HOLD says once all are there and timed)
        if ((_demoWait += dt) < (_demoTimed >= _demo ? _demoHold : 2f))
            return;
        _demoWait = 0f;
        if (_hasGpu && _demoTimed != _demoNext)
        {
            _demoTimed = _demoNext;
            Compare();
            return;
        }
        if (_demoNext >= _demo)
        {
            Log.Info($"propeller: done, {Physics.Stats.Bodies} objects");
            Quit();
        }
        _demoNext = Math.Min(_demoNext + 4000, _demo);
    }

    private void ShowHud(float dt)
    {
        if ((_hudTimer -= dt) > 0f)
            return;
        _hudTimer = 0.25f;
        PhysicsStats s = Physics.Stats;
        if (s.Steps > _shownAt.Steps)
            _stepMs = (s.TotalMs - _shownAt.TotalMs) / (s.Steps - _shownAt.Steps);
        _shownAt = s;
        string where = (s.GpuContacts > 0 ? "GPU" : "CPU") + (_timing != 0 ? " (timing both...)" : _where == Where.Auto ? " (automatic)" : "");
        Hud.Show($"Objects  {s.Bodies}   awake {s.Awake}   contacts {s.Contacts}\n" +
                 $"Physics  {where}   {Number(_stepMs, "0.0")} ms a step\n" +
                 $"Frames   {Number(Performance.Current.Fps, "0")} fps\n" +
                 (_compared.Length > 0 ? _compared + "\n" : "") +
                 "\nSpace: 100 more (hold: keep adding)   R: empty   Up / Down: propeller speed\n" +
                 (_hasGpu ? "G: physics on GPU / CPU / automatic   C: time both\n" : "(no GPU physics on this machine)\n") +
                 "Right mouse drag: look around   Wheel: nearer, farther");
    }

    private static string Number(double v, string format) => v.ToString(format, CultureInfo.InvariantCulture);
}
