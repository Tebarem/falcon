using System;
using System.Numerics;
using Falcon;

namespace Bench;

/// <summary>With PIECE_CHECK in the environment (the test physics_gpu_pieces): Physics.SpawnPieces puts pieces where
/// they were told, thrown as they were told; the oldest make room for more; Physics.Blast throws them outwards; and a
/// static body whose entity is disabled leaves room for them in the same step. What Physics.Velocity says while steps
/// run in the background is how they move, at any moment, and nothing a script adds to it is lost. Fast ones don't
/// pass through a thin wall.</summary>
public sealed class PieceCheck : GameSystem
{
    private const int Pieces = 1500, Shots = 400;
    private readonly bool _on = !string.IsNullOrEmpty(Environment.GetEnvironmentVariable("PIECE_CHECK"));
    private readonly Entity[] _first = new Entity[Pieces], _second = new Entity[Pieces];
    private readonly Piece[] _pieces = new Piece[Pieces];
    private Entity _wall, _inside;
    private int _frame, _stage;
    private double _since;
    private readonly Entity[] _spun = new Entity[2], _shots = new Entity[Shots];
    private int _asked, _wrong, _pushes;

    private static Vector3 Home(int i) => new(500f + i % 50 * 4f, 200f + i / 50 * 4f, 0f);
    private static Vector3 Thrown(int i) => new(0f, 0f, 2f + i % 7);
    private static readonly Quaternion s_turn = Quaternion.CreateFromAxisAngle(Vector3.UnitZ, 0.7f);

    public override void OnStart()
    {
        if (!_on)
            return;
        Physics.Gravity = Vector3.Zero;
        Say("reserved", Physics.ReservePieces(1000) == 1000, "1000");
        Entity thin = Ecs.Create();  // (5 cm; a shot goes 2 m a step)
        Ecs.Set(thin, WorldTransform.From(new Vector3(-500f, 100f, 0f), Quaternion.Identity, Vector3.One));
        Ecs.Set(thin, new Collider { friction = 0.5f, Size = new Vector3(60f, 60f, 0.05f) });
        _wall = Ecs.Create();
        Ecs.Set(_wall, WorldTransform.From(new Vector3(-300f, 100f, 0f), Quaternion.Identity, Vector3.One));
        var c = new Collider { friction = 0.5f, Size = new Vector3(4f, 4f, 0.5f) };
        Ecs.Set(_wall, c);
    }

    public override void OnUpdate(float dt)
    {
        if (!_on)
            return;
        ++_frame;
        if (_stage == 0 && _frame == 60)
        {
            for (int i = 0; i < Pieces; ++i)
                _pieces[i] = new Piece { Position = Home(i), Rotation = s_turn, Half = new Vector3(0.5f, 0.2f, 0.4f), Velocity = Thrown(i), Mesh = -1 };
            Physics.SpawnPieces(_pieces, _first);
            Next();
        }
        else if (_stage == 1 && Time.Total - _since <= 1.0)
        {
            for (int i = _frame % 50; i < Pieces; i += 50, ++_asked)
                if (Vector3.Distance(Physics.Velocity(_first[i]), Thrown(i)) > 0.05f || Physics.AngularVelocity(_first[i]).Length() > 0.05f)
                    ++_wrong;
        }
        else if (_stage == 1)
        {
            Say("velocity", _wrong == 0 && _asked > 1000, $"{_wrong} of {_asked} wrong");
            int bad = 0;
            for (int i = 0; i < Pieces; ++i)
            {
                Vector3 gone = _first[i].Position - Home(i);
                if (MathF.Abs(gone.X) + MathF.Abs(gone.Y) > 0.05f || gone.Z < 0.8f * Thrown(i).Z || Vector3.Distance(Physics.Velocity(_first[i]), Thrown(i)) > 0.05f ||
                    MathF.Abs(Quaternion.Dot(_first[i].Rotation, s_turn)) < 0.999f)
                    ++bad;
            }
            Say("thrown", bad == 0, $"{bad} of {Pieces} wrong");
            // More than there is room for: the oldest are these now.
            for (int i = 0; i < Pieces; ++i)
                _pieces[i] = new Piece { Position = Home(i) + new Vector3(0f, 0f, 100f), Half = new Vector3(0.3f), Mesh = -1 };
            Physics.SpawnPieces(_pieces, _second);
            int again = 0;
            foreach (Entity e in _second)
                again += Array.IndexOf(_first, e) >= 0 ? 1 : 0;
            Say("made room", again > 0 && again < Pieces && _second[^1].Position == _pieces[^1].Position, $"{again} of the first are among the second");
            Next();
        }
        else if (_stage == 2 && Time.Total - _since > 0.5)
        {
            Physics.Blast(Home(775) + new Vector3(0f, 0f, 100f), 20f, 10f);
            Next();
        }
        else if (_stage == 3 && Time.Total - _since > 0.5)
        {
            Vector3 center = Home(775) + new Vector3(0f, 0f, 100f);
            int bad = 0, near = 0;
            for (int i = 0; i < Pieces; ++i)
            {
                Vector3 way = _pieces[i].Position - center, v = Physics.Velocity(_second[i]);
                if (way.Length() > 21f)
                    bad += v.Length() > 0.01f ? 1 : 0;
                else if (way.Length() is > 0.1f and < 16f)
                {
                    ++near;
                    bad += Vector3.Dot(way, v) <= 0f ? 1 : 0;
                }
            }
            Say("blast", bad == 0 && near > 20, $"{bad} wrong, {near} near");
            // In the place of a wall that goes in the same step: were it still there, it would push the piece out.
            _wall.Enabled = false;
            var one = new Piece { Position = new Vector3(-300f, 100f, 0f), Half = new Vector3(0.2f), Mesh = -1 };
            Span<Entity> made = stackalloc Entity[1];
            Physics.SpawnPieces(new ReadOnlySpan<Piece>(in one), made);
            _inside = made[0];
            Next();
        }
        else if (_stage == 4 && Time.Total - _since > 0.5)
        {
            Say("in a wall's place", Vector3.Distance(_inside.Position, new Vector3(-300f, 100f, 0f)) < 0.01f, $"at {_inside.Position}");
            Span<Piece> two = [new Piece { Position = new Vector3(-350f, 100f, 0f), Half = new Vector3(0.3f), Velocity = new Vector3(0f, 1f, 0f), AngularVelocity = new Vector3(0f, 3f, 0f), Mesh = -1 },
                               new Piece { Position = new Vector3(-360f, 100f, 0f), Half = new Vector3(0.3f), Mesh = -1 }];
            // (a body thrown just before: known at once, though no step has moved it)
            Entity ball = Physics.Spawn(BodyShape.Sphere, new Vector3(-370f, 100f, 0f), new Vector3(0.3f), new Vector3(0f, 0f, 7f), Vector3.One);
            Physics.SpawnPieces(two, _spun);
            Say("just thrown", Vector3.Distance(Physics.Velocity(ball), new Vector3(0f, 0f, 7f)) < 0.01f, $"{Physics.Velocity(ball)}");
            (_asked, _wrong) = (0, 0);
            for (int i = 0; i < Shots; ++i)
                _pieces[i] = new Piece { Position = new Vector3(-519f + i % 20 * 2f, 81f + i / 20 * 2f, -15f - i % 13 * 0.17f), Rotation = s_turn, Half = new Vector3(0.1f, 0.15f, 0.12f),
                                         Velocity = new Vector3(0f, 0f, 90f + i % 40), Mesh = -1 };
            Physics.SpawnPieces(_pieces.AsSpan(0, Shots), _shots);
            Next();
        }
        else if (_stage == 5 && Time.Total - _since <= 0.5)
        {
            // (slowed a little by its damping)
            ++_asked;
            if (Vector3.Distance(Physics.Velocity(_spun[0]), new Vector3(0f, 1f, 0f)) > 0.05f ||
                Vector3.Distance(Physics.AngularVelocity(_spun[0]), new Vector3(0f, 3f, 0f)) > 0.4f)
                ++_wrong;
            if (_frame % 3 == 0 && ++_pushes > 0)
                Physics.SetVelocity(_spun[1], Physics.Velocity(_spun[1]) + new Vector3(0.1f, 0f, 0f));
        }
        else if (_stage == 5)
        {
            float x = Physics.Velocity(_spun[1]).X;
            Say("turning", _wrong == 0 && _asked > 5, $"{_wrong} of {_asked} wrong");
            Say("pushed", _pushes > 2 && MathF.Abs(x - 0.1f * _pushes) < 0.02f + 0.01f * _pushes, $"{x} after {_pushes} pushes");
            int through = 0;
            foreach (Entity e in _shots)
                through += e.Position.Z > 0f || float.IsNaN(e.Position.Z) ? 1 : 0;
            Say("stopped", through == 0, $"{through} of {Shots} went through");
            _stage = 6;
            Game.Quit();
        }
    }

    private void Next()
    {
        ++_stage;
        _since = Time.Total;
    }

    private static void Say(string what, bool right, string how) => Log.Info($"piece check: {what} {(right ? "ok" : "BAD")} ({how})");
}
