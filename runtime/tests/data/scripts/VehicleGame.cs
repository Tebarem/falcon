using System;
using System.Collections.Generic;
using System.Numerics;
using System.Runtime.CompilerServices;
using Falcon;
using Falcon.Level;

namespace ScriptTest;

// editor_script_vehicle: splines (lengths, an arc, the nearest point, meshes bent, repeated and swept
// into a live mesh, frames) and a Vehicle on a box body (it settles on its springs, drives straight,
// stays upright, turns right and brakes), each check "ok" or "BAD" on the HUD once it is known.
public sealed class VehicleGame : Game
{
    [ModuleInitializer]
    internal static void Register() => Register<VehicleGame>();

    private Entity _car;
    private Vehicle? _vehicle;
    private double _started = -1;
    private string _splines = "", _settled = "", _drove = "", _turned = "", _braked = "";
    private LiveMesh? _live;

    private static string Ok(bool ok) => ok ? "ok" : "BAD";

    private static bool Near(Vector3 a, Vector3 b, float within) => Vector3.Distance(a, b) <= within;

    public override void OnStart()
    {
        // Splines.
        Spline straight = Spline.Through([new Vector3(0, 0, 0), new Vector3(10, 0, 0)]);
        bool length = MathF.Abs(straight.Length - 10f) < 0.01f;
        Spline arc = Spline.Arc(Vector3.Zero, -Vector3.UnitZ, new Vector3(10, 0, -10));
        SplineFrame mid = arc.At(arc.Length * 0.5f), end = arc.At(arc.Length);
        float r = 10f, h = MathF.Sqrt(0.5f);
        bool round = MathF.Abs(arc.Length - MathF.PI * 5f) < 0.05f && Near(mid.Position, new Vector3(r - r * h, 0, -r * h), 0.05f) &&
                     Near(end.Tangent, Vector3.UnitX, 0.01f) && Near(mid.Up, Vector3.UnitY, 0.001f);
        float along = straight.Closest(new Vector3(4, 0, 3), out float away);
        bool closest = MathF.Abs(along - 4f) < 0.01f && MathF.Abs(away - 3f) < 0.01f;

        // A 1 m box (along -Z) repeated along the arc: 16 copies.
        Vector3[] box = [new(-0.5f, 0, 0), new(0.5f, 0, 0), new(0.5f, 0.2f, 0), new(-0.5f, 0.2f, 0),
                         new(-0.5f, 0, -1), new(0.5f, 0, -1), new(0.5f, 0.2f, -1), new(-0.5f, 0.2f, -1)];
        Vector3[] up = new Vector3[8];
        Array.Fill(up, Vector3.UnitY);
        uint[] tris = [0, 1, 2, 0, 2, 3, 4, 6, 5, 4, 7, 6];
        var pos = new List<Vector3>();
        var nrm = new List<Vector3>();
        var uv = new List<Vector2>();
        var idx = new List<uint>();
        int copies = SplineMesh.Repeat(arc, box, up, ReadOnlySpan<Vector2>.Empty, tris, 1f, pos, nrm, uv, idx);
        bool bent = copies == 16 && pos.Count == 128 && idx.Count == 16 * 12 && Near(pos[0], new Vector3(-0.5f, 0, 0), 0.001f) &&
                    Near(pos[^4], new Vector3(10, 0, -10.5f), 0.01f);

        // A square swept along it, a ring each 0.5 m, flat-shaded, into a live mesh.
        pos.Clear(); nrm.Clear(); uv.Clear(); idx.Clear();
        Vector2[] square = [new(-0.2f, 0), new(0.2f, 0), new(0.2f, 0.4f), new(-0.2f, 0.4f)];
        SplineMesh.Extrude(arc, square, 0.5f, true, false, pos, nrm, uv, idx, new Vector2(0, 0));
        bool swept = pos.Count == 33 * 8 && idx.Count == 32 * 4 * 6 && Near(nrm[4], Vector3.UnitY, 0.001f);
        _live = LiveMesh.Create(new Vector3(-20, 0, 0));
        bool live = _live != null && _live.Set(pos.ToArray(), nrm.ToArray(), uv.ToArray(), idx.ToArray(), ReadOnlySpan<uint>.Empty);
        var frames = new List<SplineFrame>();
        bool placed = arc.Frames(2f, frames) == 9 && Near(frames[^1].Position, new Vector3(10, 0, -10), 0.01f) &&
                      Near(Vector3.Transform(Vector3.Zero, frames[0].Matrix()), Vector3.Zero, 1e-4f) &&
                      Near(Vector3.TransformNormal(-Vector3.UnitZ, frames[0].Matrix()), -Vector3.UnitZ, 1e-3f);
        _splines = $"spline {Ok(length)} arc {Ok(round)} closest {Ok(closest)} bend {Ok(bent)} extrude {Ok(swept)} live {Ok(live)} frames {Ok(placed)}";

        // The car.
        _car = Entity.Find("Car");
        _vehicle = _car.AddComponent<Vehicle>();
        _vehicle.Mass = 1200f;
        _vehicle.AddFourWheels(0.9f, 2.8f, -0.1f, 0.4f);
    }

    public override void OnUpdate(float dt)
    {
        if (_vehicle == null)
            return;
        if (_started < 0)
            _started = Time.Total;
        double t = Time.Total - _started;
        Vehicle v = _vehicle;
        Vector3 at = _car.Position, ahead = Vector3.Transform(-Vector3.UnitZ, _car.Rotation);
        bool upright = Vector3.Transform(Vector3.UnitY, _car.Rotation).Y > 0.95f;
        if (t >= 1.0 && _settled.Length == 0)
        {
            bool all = true;
            foreach (VehicleWheel w in v.Wheels)
                all &= w.Grounded && w.Compression > 0.1f && w.Compression < 0.9f;
            Vector3 pose = v.WheelPose(0).Translation;
            bool posed = Near(pose, v.Wheels[0].Mount - Vector3.UnitY * v.Wheels[0].Drop, 1e-4f);
            _settled = $"settled {Ok(all && v.Grounded && upright)} posed {Ok(posed)}";
            v.Throttle = 1f;
        }
        if (t >= 4.0 && _drove.Length == 0)
        {
            _drove = $"drove {Ok(at.Z < -8f && v.ForwardSpeed > 5f)} straight {Ok(MathF.Abs(at.X) < 1f)} upright {Ok(upright)}";
            v.Steer = 1f;
        }
        if (t >= 6.0 && _turned.Length == 0)
        {
            _turned = $"turned {Ok(ahead.X > 0.3f && upright)}";
            v.Throttle = 0f;
            v.Steer = 0f;
            v.Brake = 1f;
        }
        if (t >= 9.0 && _braked.Length == 0)
            _braked = $"braked {Ok(v.Speed < 0.5f && upright)}";
        Hud.Show($"{_splines} {_settled} {_drove} {_turned} {_braked}".Trim());
    }
}
