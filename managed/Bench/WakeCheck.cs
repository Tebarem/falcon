using System;
using System.Diagnostics;
using System.Numerics;
using System.Threading;
using Falcon;

namespace Bench;

/// <summary>With WAKE_CHECK in the environment (the test physics_gpu_wake): bodies enabled by the thousand while
/// steps run in the background. They go into the world with the next step, thrown as they were told to be; what
/// asks for one before finds it there; one disabled again never appears. Then long frames, one after the other:
/// the simulation keeps up with the clock.</summary>
public sealed class WakeCheck : GameSystem
{
    private const int Bodies = 2000;
    private readonly Entity[] _bodies = new Entity[Bodies];
    private readonly bool _on = !string.IsNullOrEmpty(Environment.GetEnvironmentVariable("WAKE_CHECK"));
    private int _frame, _stage;
    private double _since;
    private long _clock;
    private PhysicsStats _then;

    private static Vector3 Home(int i) => new(500f + i % 50 * 4f, 200f + i / 50 * 4f, 0f);
    private static Vector3 Thrown(int i) => new(0f, 0f, 2f + i % 7);

    public override void OnStart()
    {
        if (!_on)
            return;
        Physics.Gravity = Vector3.Zero;
        for (int i = 0; i < Bodies; ++i)
        {
            _bodies[i] = Physics.Spawn(BodyShape.Box, Home(i), new Vector3(0.5f), Vector3.Zero, Vector3.One);
            _bodies[i].Enabled = false;
        }
    }

    public override void OnUpdate(float dt)
    {
        if (!_on)
            return;
        ++_frame;
        if (_stage == 0 && _frame == 60)
        {
            for (int i = 0; i < Bodies; ++i)
            {
                _bodies[i].Enabled = true;
                Physics.SetVelocity(_bodies[i], new Vector3(9f, 9f, 9f));
                Physics.SetVelocity(_bodies[i], Thrown(i));  // (the last one counts)
                Physics.SetAngularVelocity(_bodies[i], new Vector3(0f, 1f, 0f));
                if (i % 100 == 0)
                    _bodies[i].Enabled = false;
            }
            Next();
        }
        else if (_stage == 1 && Time.Total - _since > 1.0)
        {
            int bad = 0;
            for (int i = 0; i < Bodies; ++i)
            {
                Vector3 gone = _bodies[i].Position - Home(i);
                bool still = i % 100 == 0;
                bool right = still ? gone.Length() < 0.01f && !_bodies[i].Enabled
                                   : MathF.Abs(gone.X) + MathF.Abs(gone.Y) < 0.05f && gone.Z > 0.8f * Thrown(i).Z &&
                                     Vector3.Distance(Physics.Velocity(_bodies[i]), Thrown(i)) < 0.05f &&
                                     MathF.Abs(Physics.AngularVelocity(_bodies[i]).Y - 0.9f) < 0.08f;  // (spins are damped a little)
                if (!right && bad < 3)
                    Log.Info($"wake check: body {i} went {gone}, at {Physics.Velocity(_bodies[i])} and {Physics.AngularVelocity(_bodies[i])}, thrown at {Thrown(i)}");
                bad += right ? 0 : 1;
            }
            Say("thrown", bad == 0, $"{bad} of {Bodies} wrong");
            // Asked for before a step: it is there, and gone when disabled.
            Entity one = _bodies[0];
            one.Enabled = true;
            Physics.SetVelocity(one, new Vector3(0f, 0f, 5f));
            bool told = Vector3.Distance(Physics.Velocity(one), new Vector3(0f, 0f, 5f)) < 0.001f;
            bool hit = Physics.Raycast(Home(0) - new Vector3(0f, 0f, 3f), Vector3.UnitZ, out SurfaceHit h, 4f) && h.Entity == one;
            one.Enabled = false;
            bool none = !Physics.Raycast(Home(0) - new Vector3(0f, 0f, 3f), Vector3.UnitZ, out h, 4f);
            Say("asked for", told && hit && none, $"velocity {told}, hit {hit}, gone {none}");
            Next();
        }
        else if (_stage == 2)
        {
            Thread.Sleep(30);
            double seconds = Stopwatch.GetElapsedTime(_clock).TotalSeconds;
            if (seconds < 0.3)  // (one long frame isn't a rule yet)
                _then = Physics.Stats;
            else if (seconds > 2.0)
            {
                double rate = (Physics.Stats.Steps - _then.Steps) / (seconds - 0.3);
                Say("long frames", rate > 48.0, $"{rate:0} steps a second");
                _stage = 3;
                Game.Quit();
            }
        }
    }

    private void Next()
    {
        ++_stage;
        _since = Time.Total;
        _clock = Stopwatch.GetTimestamp();
    }

    private static void Say(string what, bool right, string how) => Log.Info($"wake check: {what} {(right ? "ok" : "BAD")} ({how})");
}
