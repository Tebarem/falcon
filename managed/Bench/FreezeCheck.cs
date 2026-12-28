using System;
using System.Numerics;
using Falcon;

namespace Bench;

/// <summary>With FREEZE_CHECK in the environment (the test physics_gpu_freeze): stacks among bodies that never rest are
/// frozen one by one on the GPU, and awake for all others. They fall when what they stand on goes (a static shelf, the
/// box below), ride a slow lift, and one that is pushed moves at once.</summary>
public sealed class FreezeCheck : GameSystem
{
    // (all together fewer than the boxes there are: the oldest would be used again)
    private const int Stacks = 140, High = 5, Movers = 200;
    private const float Half = 0.4f;
    private readonly bool _on = !string.IsNullOrEmpty(Environment.GetEnvironmentVariable("FREEZE_CHECK"));
    private readonly Entity[] _shelved = new Entity[Stacks * High], _standing = new Entity[Stacks * High], _lifted = new Entity[Stacks], _movers = new Entity[Movers];
    private readonly float[] _was = new float[Stacks * High];
    private Entity _shelf, _lift;
    private int _frame, _stage;
    private double _since;
    private float _liftedBy;

    private static readonly Vector3 s_shelf = new(600f, 230f, 0f), s_floor = new(600f, 200f, 0f), s_lift = new(700f, 200f, 0f);

    private static Vector3 At(Vector3 origin, int stack, int level) =>
        origin + new Vector3(stack % 20 * 1.5f - 14f, 0.5f + Half + level * 2f * Half, stack / 20 * 1.5f - 7f);

    private static Entity Slab(Vector3 at)
    {
        Entity e = Ecs.Create();
        Ecs.Set(e, WorldTransform.From(at, Quaternion.Identity, Vector3.One));
        Ecs.Set(e, new Collider { friction = 0.6f, Size = new Vector3(40f, 1f, 24f) });
        return e;
    }

    public override void OnStart()
    {
        if (!_on)
            return;
        _shelf = Slab(s_shelf);
        Slab(s_floor);
        _lift = Slab(s_lift);
    }

    private static void Build(Vector3 origin, int high, Entity[] into)
    {
        var pieces = new Piece[into.Length];
        for (int i = 0; i < pieces.Length; ++i)
            pieces[i] = new Piece { Position = At(origin, i / high, i % high), Half = new Vector3(Half), Mesh = -1 };
        Physics.SpawnPieces(pieces, into);
    }

    // (a frozen one has no velocity at all; one that only lies still has some)
    private static int Frozen(Entity[] bodies)
    {
        int n = 0;
        foreach (Entity e in bodies)
            n += Physics.Velocity(e) == Vector3.Zero ? 1 : 0;
        return n;
    }

    public override void OnUpdate(float dt)
    {
        if (!_on)
            return;
        ++_frame;
        // Some always move: nothing sleeps meanwhile.
        for (int i = 0; _stage > 0 && i < Movers; ++i)
            if (_movers[i].Position.Y < 290f)
                Physics.SetVelocity(_movers[i], new Vector3(0f, 12f, 0f));
        if (_stage == 0 && _frame == 60)
        {
            Physics.SetType(_lift, BodyType.Kinematic);
            Build(s_shelf, High, _shelved);
            Build(s_floor, High, _standing);
            Build(s_lift, 1, _lifted);
            var pieces = new Piece[Movers];
            for (int i = 0; i < Movers; ++i)
                pieces[i] = new Piece { Position = new Vector3(800f + i % 20 * 3f, 300f, i / 20 * 3f), Half = new Vector3(0.3f), Mesh = -1 };
            Physics.SpawnPieces(pieces, _movers);
            Next();
        }
        else if (_stage == 1 && Time.Total - _since > 4.0)
        {
            int a = Frozen(_shelved), b = Frozen(_standing), high = 0;
            for (int i = 0; i < _shelved.Length; ++i)
                high += MathF.Abs(_shelved[i].Position.Y - At(s_shelf, i / High, i % High).Y) > 0.05f ? 1 : 0;
            Say("frozen", a > 630 && b > 630 && high == 0 && Physics.Stats.Awake > 1600, $"{a} and {b} of {Stacks * High}, {Physics.Stats.Awake} awake, {high} not in place");
            _shelf.Enabled = false;
            for (int i = 0; i < Stacks; ++i)
                _standing[i * High].Enabled = false;
            Next();
        }
        else if (_stage == 2 && Time.Total - _since > 1.5)
        {
            int hang = 0, stay = 0;
            foreach (Entity e in _shelved)
                hang += e.Position.Y > s_shelf.Y - 4f ? 1 : 0;
            for (int i = 0; i < _standing.Length; ++i)
                stay += i % High != 0 && _standing[i].Position.Y > At(s_floor, i / High, i % High).Y - 1.8f * Half ? 1 : 0;
            Say("shelf gone", hang == 0, $"{hang} hang in the air");
            Say("lowest gone", stay == 0, $"{stay} hang in the air");
            _liftedBy = 0f;
            Next();
        }
        else if (_stage == 3 && Time.Total - _since <= 4.0)
        {
            _liftedBy += 0.1f * dt;
            _lift.Position = s_lift + new Vector3(0f, _liftedBy, 0f);
        }
        else if (_stage == 3 && Time.Total - _since > 5.0)
        {
            float worst = 0f;
            for (int i = 0; i < Stacks; ++i)
                worst = MathF.Max(worst, MathF.Abs(_lifted[i].Position.Y - At(s_lift, i, 0).Y - _liftedBy));
            Say("lift", _liftedBy > 0.3f && worst < 0.03f, $"up {_liftedBy}, at most {worst} beside it");
            int frozen = Frozen(_lifted);
            for (int i = 0; i < Stacks; ++i)
            {
                _was[i] = _lifted[i].Position.Y;
                Physics.SetVelocity(_lifted[i], new Vector3(0f, 5f, 0f));
            }
            Say("frozen again", frozen > 126, $"{frozen} of {Stacks}");
            Next();
        }
        else if (_stage == 4 && Time.Total - _since > 0.4)
        {
            int down = 0;
            for (int i = 0; i < Stacks; ++i)
                down += _lifted[i].Position.Y < _was[i] + 0.7f ? 1 : 0;
            Say("pushed", down == 0, $"{down} of {Stacks} stayed");
            _stage = 5;
            Game.Quit();
        }
    }

    private void Next()
    {
        ++_stage;
        _since = Time.Total;
    }

    private static void Say(string what, bool right, string how) => Log.Info($"freeze check: {what} {(right ? "ok" : "BAD")} ({how})");
}
