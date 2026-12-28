using System;
using System.Globalization;
using System.Numerics;
using System.Runtime.CompilerServices;
using Falcon;

namespace Demolition;

/// <summary>
/// A city, and ways to be rid of it: Space blows up the building in the middle of the view, B brings it down as a
/// demolition crew would, N does that to the whole city, one after the other, and the left mouse button sets off a
/// charge where it points. R builds it all again, T is slow motion.
/// DEMOLITION_DEMO=blast, =collapse, =flatten, =street, =shore (only looks out to sea) or =rebuild (a blast, undone in the middle of it) does it by itself, logs what it cost and quits.
/// </summary>
public sealed class DemolitionGame : Game
{
    [ModuleInitializer]
    internal static void Register() => Register<DemolitionGame>();

    private const float Slow = 0.2f;

    private float _hudTimer, _stepMs, _demoTime, _worstMs, _worstFrame, _shotTimer;
    private int _demoStage, _demoFrames, _shot;
    private bool _slow, _sawGpu;
    private PhysicsStats _shownAt;
    private string? _demo;

    public override void OnStart()
    {
        _demo = Environment.GetEnvironmentVariable("DEMOLITION_DEMO");
        Physics.SetMaxSteps(2);  // (the worst moment in slow motion rather than frames that stand still)
    }

    public override void OnStop()
    {
        Time.Scale = 1f;
        Hud.Clear();
    }

    public override void OnUpdate(float dt)
    {
        if (Systems.Get<City>() is not { } city)
            return;
        if (Input.Pressed(Key.Space))
            city.BlowUp(BlastCamera.Target);
        if (Input.Pressed(Key.B))
            city.BringDown(BlastCamera.Target);
        if (Input.Pressed(Key.N))
            city.Flatten();
        if (Input.Pressed(Key.R))
            city.Rebuild();
        if (Input.Pressed(Key.T))
        {
            _slow = !_slow;
            Time.Scale = _slow ? Slow : 1f;
        }
        if (Input.Pressed(MouseButton.Left))
        {
            (Vector3 from, Vector3 way) = Camera.ScreenToRay(Input.MouseViewPosition);
            if (Physics.Raycast(from, way, out SurfaceHit hit, 500f))
                city.Charge(hit.Point - hit.Normal * 0.6f, 5.2f, 20f);
        }
        if (!string.IsNullOrEmpty(_demo))
            PlayDemo(city, dt);
        ShowHud(city);
    }

    private static readonly Vector3[] s_street = [new(-4.8f, 0.7f, -32f), new(-11f, 1.6f, -34f), new(-12f, 6.5f, -38f), new(-3f, 0f, -26f)];

    private void PlayDemo(City city, float dt)
    {
        float real = Time.UnscaledDelta;
        _demoTime += dt;  // (the game's time: captures run by it)
        if (_demoStage == 0)
        {
            if (_demo == "street" && Time.Frame < 3)
                BlastCamera.Look(new Vector3(-5f, 2.5f, -30f), 0.62f, 0.08f, 13f);
            if (_demo == "shore" && Time.Frame < 3)  // (from above, the corner farthest from the sun and the sea behind it)
                BlastCamera.Look(new Vector3(-90f, 1f, -90f), 0.75f, 0.62f, 170f);
            if (_demoTime < 3f || _demo == "shore")
                return;
            _demoStage = 1;
            _demoTime = 0f;
            _shownAt = Physics.Stats;
            if (_demo == "street")
                for (int i = 0; i < 4; ++i)  // a car, the shop front behind it, the storey above, the road
                    city.Charge(s_street[i], 4.6f, 15f, 0.9f * i);
            else if (_demo == "flatten")
                city.Flatten();
            else if (_demo == "collapse")
                city.BringDown(BlastCamera.Target);
            else
                city.BlowUp(BlastCamera.Target);
            return;
        }
        if (_demo == "rebuild" && _demoStage == 1 && _demoTime > 3f)
        {
            _demoStage = 2;
            city.Rebuild();
        }
        ++_demoFrames;
        _worstFrame = MathF.Max(_worstFrame, real);
        PhysicsStats s = Physics.Stats;
        _worstMs = MathF.Max(_worstMs, s.StepMs);
        _sawGpu |= s.GpuContacts > 0;
        if ((_shotTimer -= dt) <= 0f)
        {
            _shotTimer = 0.5f;
            _shot += city.Shot();
        }
        if (_demoTime < (_demo == "flatten" ? 32f : 12f))
            return;
        Log.Info(string.Create(CultureInfo.InvariantCulture,
            $"demolition: done, {city.Broken} of {city.Panels} parts broken into {city.Spawned} pieces, {city.Fallen()} of {city.Buildings} buildings down, {city.Under()} pieces under the ground, {_shot} shot out, {_demoFrames / _demoTime:0} fps, longest frame {_worstFrame * 1000f:0.0} ms, longest step {_worstMs:0.0} ms, {(s.Steps - _shownAt.Steps) / _demoTime:0.0} steps a second, {(_sawGpu ? "on the GPU" : "on the CPU")}"));
        Quit();
    }

    private void ShowHud(City city)
    {
        if ((_hudTimer -= Time.UnscaledDelta) > 0f)
            return;
        _hudTimer = 0.25f;
        PhysicsStats s = Physics.Stats;
        _stepMs = s.StepMs;
        Hud.Show(string.Create(CultureInfo.InvariantCulture,
            $"City     {city.Buildings - city.Fallen()} of {city.Buildings} buildings, {city.Panels - city.Broken} of {city.Panels} parts\n" +
            $"Pieces   {city.Loose}   moving {s.Awake}   contacts {s.Contacts}\n" +
            $"Physics  {(s.GpuContacts > 0 ? "GPU" : "CPU")}   {_stepMs:0.0} ms a step\n" +
            $"Frames   {Performance.Current.Fps:0} fps{(_slow ? "   slow motion" : "")}\n" +
            $"\nLeft click: a charge   Space: blow up the building in the middle   B: bring it down   N: the whole city\n" +
            $"Right mouse drag: look around   Wheel: nearer, farther   WASD: move   R: build it again   T: slow motion"));
    }
}
