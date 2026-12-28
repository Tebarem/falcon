using System;
using System.Collections.Generic;
using System.Globalization;
using System.Numerics;
using Falcon;

namespace Demolition;

/// <summary>
/// The city. Standing, it is some 21,000 static panels: window bays, slabs, columns, street, cars, trees (the
/// scene's, see Tools/build_scene.py). One that breaks gives way to its pieces, cut from it beforehand. What breaks
/// one: a blast that reaches it, or too much falling on it. One that nothing holds up any more, or whose storey
/// has too few walls and columns left, falls as it is, and breaks where it lands.
/// </summary>
public sealed class City : GameSystem
{
    private const int Pool = 78000;           // loose pieces at once; the oldest make room (project.falcon: maxBodies)
    private const float FrontSpeed = 75f;     // how fast a blast's front goes out, m/s
    private const float CrashSpeed = 6.5f;    // what a falling panel breaks at, m/s
    private const int CrashesATick = 90;
    private const float SupportsNeeded = 0.45f;  // of a storey's walls and columns: with fewer, the others give way

    private enum State : byte { Whole, Broken }

    private sealed class Panel
    {
        public required CityPart Part;
        public int Index;
        public Entity Entity;
        public bool Waiting, Held, Whole;  // (Waiting: BreakAt is set. Whole: thrown in one piece)
        public Vector3 At, Center, Tint = Vector3.One;
        public Quaternion Turn;
        public State State;
        public float BreakAt, Damage;
        public Vector3 From;  // the blast that breaks it
        public float Power, Radius;
        public Building? Of;
        public int Floor, X, Z;
        public Panel? Carries;  // (a trunk its crown)
    }

    private sealed class Building
    {
        public int W, D, Floors, Panels, Broken;
        public Vector3 Lo = new(float.MaxValue), Hi = new(float.MinValue);
        public Panel?[,,] Slabs = null!, Columns = null!, Walls = null!;
        public readonly List<Panel> All = new(), OnRoof = new();
        public int[] Supports = null!;
        public bool Changed;
        public Vector3 Center => (Lo + Hi) * 0.5f;
        public bool Standing => Broken < Panels * 0.5f;
    }

    private struct Blast
    {
        public Vector3 At;
        public float Radius, Power, Start, Front;
        public List<(float Distance, Panel Panel)>? Reach;  // nearest first (null: not begun)
        public int Next;
    }

    private readonly List<Panel> _panels = new();
    private readonly Dictionary<ulong, Panel> _panelOf = new();
    private readonly Dictionary<int, Building> _buildings = new();
    private readonly List<Panel> _waiting = new(), _breaking = new();
    private readonly List<Blast> _blasts = new();
    private readonly Dictionary<ulong, Panel> _falling = new();  // those thrown or fallen whole, by their loose body
    private readonly List<(Entity Body, Panel Panel)> _crashed = new();
    private readonly Entity[] _loose = new Entity[Pool];
    private readonly Queue<(float At, int Count)> _young = new();
    private Vector3[] _centers = [];
    private Piece[] _pieces = new Piece[4096];
    private bool[,] _direct = new bool[1, 1];
    private readonly Random _random = new(3);
    private int _pieceCount, _looseNext, _youngCount, _shotNext;
    private float _now;
    private bool _rebuild;

    public int Panels => _panels.Count;
    public int Broken { get; private set; }
    public int Buildings => _buildings.Count;
    public int Loose { get; private set; }
    public long Spawned { get; private set; }

    public int Fallen()
    {
        int n = 0;
        foreach (Building b in _buildings.Values)
            n += b.Standing ? 0 : 1;
        return n;
    }

    /// <summary>
    /// How many pieces are faster than anything here can throw them: solved wrongly, they shoot out of a pile. (a
    /// thirtieth of them a call. Not each frame: it waits for the step that is on its way)
    /// </summary>
    public int Shot()
    {
        int n = 0;
        for (int i = _shotNext++ % 30; i < Loose; i += 30)
            if (_loose[i].IsAlive && Physics.Velocity(_loose[i]).LengthSquared() > 100f * 100f)
                ++n;
        return n;
    }

    /// <summary>Loose pieces under the city's ground: none, or something went through it.</summary>
    public int Under()
    {
        int n = 0;
        for (int i = 0; i < Loose; ++i)
            if (_loose[i].IsAlive && _loose[i].Position is { Y: < -1.5f } p && MathF.Abs(p.X) < 128f && MathF.Abs(p.Z) < 128f)
                ++n;
        return n;
    }

    public override int Order => 0;

    public override void OnStart()
    {
        // The physics moves to the GPU at once: by the time thousands of pieces fly it is there.
        Physics.SetGpu(25000);
        int reserved = Physics.ReservePieces(Pool);
        Dictionary<int, CityPart> parts = CityPart.Load();
        var found = new List<(Entity Entity, CityPart Part)>();
        using (var query = new Query(Query.In<MeshInstance>()))
            foreach (Chunk c in query)
            {
                ReadOnlySpan<MeshInstance> meshes = c.Read<MeshInstance>(0);
                for (int i = 0; i < c.Count; ++i)
                    if (parts.TryGetValue((int)meshes[i].mesh, out CityPart? part))
                        found.Add((c.Entities[i], part));
            }
        // (as they were made: those numbered alike belong together, and names are found the faster in order)
        found.Sort((a, b) => a.Entity.Id.CompareTo(b.Entity.Id));
        var carriers = new Dictionary<string, Panel>();
        foreach ((Entity e, CityPart part) in found)
            Add(e, part, carriers);
        _centers = new Vector3[_panels.Count];
        for (int i = 0; i < _centers.Length; ++i)
            _centers[i] = _panels[i].Center;
        foreach ((int number, Building b) in _buildings)
            Frame(number, b);
        Log.Info($"demolition: {_panels.Count} parts, {_buildings.Count} buildings, room for {reserved} pieces");
    }

    private void Add(Entity e, CityPart part, Dictionary<string, Panel> carriers)
    {
        WorldTransform w = e.World;
        var p = new Panel { Part = part, Index = _panels.Count, Entity = e, At = w.Position, Turn = w.Rotation };
        p.Center = p.At + Vector3.Transform((part.Lo + part.Hi) * 0.5f, p.Turn);
        _panels.Add(p);
        _panelOf[e.Id] = p;
        string name = e.Name;
        switch (part.Kind)
        {
            case PartKind.Ground:
                return;
            case PartKind.Thing:
                if (part.Vehicle)
                    Tint(p, s_cars[_random.Next(s_cars.Length)]);
                else if (part.Name is "Trunk" or "Planter")
                    carriers[(part.Name == "Trunk" ? "Crown" : "Hedge") + name[name.IndexOf(' ')..]] = p;
                return;
            case PartKind.Leaves:
                float k = 0.8f + 0.2f * _random.NextSingle();
                Tint(p, new Vector3(k, k, k * (0.75f + 0.25f * _random.NextSingle())));
                if (carriers.TryGetValue(name, out Panel? on))
                    on.Carries = p;
                return;
        }
        // "<part> b<building> f<storey> x<bay> z<bay> s<side>"; a building's own ground is ground.
        if (name.StartsWith("Ground", StringComparison.Ordinal))
            return;
        int number = 0, side = 0;
        foreach (string word in name.Split(' '))
            if (word.Length > 1 && int.TryParse(word.AsSpan(1), NumberStyles.None, CultureInfo.InvariantCulture, out int v))
                switch (word[0])
                {
                    case 'b': number = v; break;
                    case 'f': p.Floor = v; break;
                    case 'x': p.X = v; break;
                    case 'z': p.Z = v; break;
                    case 's': side = v; break;
                }
        if (part.Kind == PartKind.Wall)
            (p.X, p.Z) = (side, side is 0 or 2 ? p.X : p.Z);
        if (!_buildings.TryGetValue(number, out Building? b))
            _buildings[number] = b = new Building();
        p.Of = b;
        b.All.Add(p);
        ++b.Panels;
        b.Lo = Vector3.Min(b.Lo, p.Center);
        b.Hi = Vector3.Max(b.Hi, p.Center);
        if (part.Kind == PartKind.Slab)
        {
            b.W = Math.Max(b.W, p.X + 1);
            b.D = Math.Max(b.D, p.Z + 1);
            b.Floors = Math.Max(b.Floors, p.Floor + 1);
        }
    }

    // Who stands where in a building, and its colour.
    private void Frame(int number, Building b)
    {
        b.Slabs = new Panel?[b.Floors, b.W, b.D];
        b.Columns = new Panel?[b.Floors, b.W + 1, b.D + 1];  // (the corners with them)
        b.Walls = new Panel?[b.Floors, 4, Math.Max(b.W, b.D)];
        b.Supports = new int[b.Floors];
        Vector3 tint = Vector3.One;
        foreach (Panel p in b.All)
        {
            switch (p.Part.Kind)
            {
                case PartKind.Slab: b.Slabs[p.Floor, p.X, p.Z] = p; continue;
                case PartKind.RoofThing: b.OnRoof.Add(p); continue;
                case PartKind.Column: b.Columns[p.Floor, p.X, p.Z] = p; ++b.Supports[p.Floor]; continue;
                case PartKind.Corner: b.Columns[p.Floor, p.X, p.Z] = p; ++b.Supports[p.Floor]; break;
                case PartKind.Parapet: b.OnRoof.Add(p); break;
                default:
                    b.Walls[p.Floor, p.X, p.Z] = p;
                    ++b.Supports[p.Floor];
                    if (tint == Vector3.One)
                    {
                        Vector3[] of = p.Part.Name[0] switch { 'B' => s_bricks, 'S' => s_stones, 'P' => s_plasters, _ => s_offices };
                        tint = of[number % of.Length];
                    }
                    break;
            }
        }
        foreach (Panel p in b.All)
            if (p.Part.Kind is PartKind.Wall or PartKind.Corner or PartKind.Parapet && tint != Vector3.One)
                Tint(p, tint);
    }

    private static readonly Vector3[] s_bricks = [new(1f, 0.98f, 0.96f), new(0.82f, 0.74f, 0.7f), new(0.95f, 0.88f, 0.72f), new(0.72f, 0.72f, 0.76f)];
    private static readonly Vector3[] s_stones = [new(0.99f, 1f, 1f), new(0.86f, 0.88f, 0.92f), new(1f, 0.92f, 0.8f)];
    private static readonly Vector3[] s_plasters = [new(1f, 0.99f, 1f), new(0.99f, 0.84f, 0.7f), new(0.78f, 0.88f, 0.9f), new(0.95f, 0.76f, 0.68f), new(0.86f, 0.9f, 0.78f)];
    private static readonly Vector3[] s_offices = [new(1f, 1f, 0.99f), new(0.84f, 0.94f, 1f), new(0.9f, 1f, 0.94f)];
    private static readonly Vector3[] s_cars =
        [new(0.98f, 0.98f, 1f), new(0.08f, 0.08f, 0.09f), new(0.45f, 0.47f, 0.5f), new(0.75f, 0.77f, 0.8f), new(0.55f, 0.04f, 0.03f), new(0.05f, 0.14f, 0.38f),
         new(0.95f, 0.62f, 0.05f), new(0.95f, 0.62f, 0.05f), new(0.1f, 0.24f, 0.16f), new(0.5f, 0.42f, 0.32f)];

    private static void Tint(Panel p, Vector3 color)
    {
        p.Tint = color;
        Renderer.SetTint(p.Entity, new Vector4(color, 1f));
    }

    /// <summary>A charge: it goes off in <paramref name="delay"/> seconds, breaks what is within
    /// <paramref name="radius"/> and throws it out at up to <paramref name="power"/> m/s.</summary>
    public void Charge(Vector3 at, float radius, float power, float delay = 0f) =>
        _blasts.Add(new Blast { At = at, Radius = radius, Power = power, Start = _now + delay });

    // The one standing nearest to a place.
    private Building? Nearest(Vector3 to)
    {
        Building? best = null;
        float least = float.MaxValue;
        foreach (Building b in _buildings.Values)
        {
            Vector3 d = Vector3.Max(Vector3.Max(b.Lo - to, to - b.Hi), Vector3.Zero);
            float distance = new Vector2(d.X, d.Z).Length() + Vector3.Distance(b.Center, to) * 0.01f;
            if (b.Standing && distance < least)
                (best, least) = (b, distance);
        }
        return best;
    }

    /// <summary>The building nearest to a place, all at once, from the inside.</summary>
    public void BlowUp(Vector3 near, float delay = 0f)
    {
        if (Nearest(near) is not { } b)
            return;
        Vector3 size = b.Hi - b.Lo, c = b.Center;
        for (int i = 0; i < 6; ++i)  // some rooms go first, one storey after the other
            Charge(c + new Vector3((i % 2 == 0 ? -0.36f : 0.36f) * size.X, ((i + 0.5f) / 6f - 0.5f) * size.Y, (i % 3 - 1) * 0.34f * size.Z), 4.2f, 17f, delay + 0.13f * i);
        Charge(new Vector3(c.X, b.Lo.Y + size.Y * 0.36f, c.Z), Math.Clamp(size.Length() * 0.62f, 14f, 27f), 34f, delay + 1.05f);
    }

    /// <summary>As the trade does it: the columns of its lowest storeys, from one end to the other.</summary>
    public void BringDown(Vector3 near)
    {
        if (Nearest(near) is { } b)
            BringDown(b, 0f, 2);
    }

    private void BringDown(Building b, float delay, int step)
    {
        for (int f = 0; f < Math.Min(b.Floors, 5); f += 4)
            for (int x = 0; x <= b.W; x += step)
                for (int z = 0; z <= b.D; z += step)
                    Charge(new Vector3(b.Lo.X + (b.Hi.X - b.Lo.X) * x / b.W, 1.9f + f * 3.2f, b.Lo.Z + (b.Hi.Z - b.Lo.Z) * z / b.D), 3.1f + (step - 2) * 3.2f, 9f,
                           delay + 0.16f * x + 0.04f * z + 0.18f * f);
    }

    /// <summary>All that stands, from one end of the city to the other.</summary>
    public void Flatten()
    {
        foreach (Building b in _buildings.Values)
            if (b.Standing)
                BringDown(b, (b.Center.X + b.Center.Z + 240f) * 0.055f, 3);
    }

    public void Rebuild() => _rebuild = true;

    public override void OnFixedUpdate(float dt)
    {
        _now += dt;
        if (_rebuild)
        {
            PutBack();
            return;
        }
        for (int i = _blasts.Count - 1; i >= 0; --i)
        {
            Blast b = _blasts[i];
            if (b.Start > _now)
                continue;
            if (b.Reach == null)
            {
                Begin(ref b);
                Physics.Blast(b.At, b.Radius * 1.15f, b.Power);  // (pieces that lie or fly about already)
                Systems.Get<Effects>()?.Explosion(b.At, b.Radius);
            }
            b.Front += FrontSpeed * dt;
            for (; b.Next < b.Reach!.Count && b.Reach[b.Next].Distance <= b.Front; ++b.Next)
                Hit(b.Reach[b.Next].Panel, b.Reach[b.Next].Distance, b);
            _blasts[i] = b;
            if (b.Next == b.Reach.Count)
                _blasts.RemoveAt(i);
        }
        foreach (Building b in _buildings.Values)
            if (b.Changed)
                FindUnheld(b);
        for (int i = _waiting.Count - 1; i >= 0; --i)
        {
            Panel p = _waiting[i];
            if (p.State == State.Whole && p.BreakAt > _now)
                continue;
            _waiting[i] = _waiting[^1];
            _waiting.RemoveAt(_waiting.Count - 1);
            if (p.State != State.Whole)
                continue;
            p.State = State.Broken;
            _breaking.Add(p);
            if (p.Of != null)
            {
                ++p.Of.Broken;
                p.Of.Changed = true;
            }
            if (p.Carries is { State: State.Whole } on)
                Break(on, 0.03f, p.From, p.Power * 0.7f, p.Radius);
        }
        Shatter();
    }

    // What a blast can reach, nearest first.
    private void Begin(ref Blast b)
    {
        b.Reach = new();
        float most = b.Radius * 1.3f;
        for (int i = 0; i < _centers.Length; ++i)
        {
            float d = Vector3.DistanceSquared(_centers[i], b.At);
            if (d < most * most && _panels[i].State == State.Whole)
                b.Reach.Add((MathF.Sqrt(d), _panels[i]));
        }
        b.Reach.Sort((x, y) => x.Distance != y.Distance ? x.Distance.CompareTo(y.Distance) : x.Panel.Index.CompareTo(y.Panel.Index));
    }

    private void Hit(Panel p, float distance, in Blast b)
    {
        // (ragged edges; the ground only close by; a car farther off is thrown rather than torn)
        float reach = b.Radius * p.Part.Kind switch
        {
            PartKind.Ground => 0.48f,
            PartKind.Thing => 1.25f,
            PartKind.Leaves => 1.1f,
            _ => 0.85f + 0.3f * _random.NextSingle(),
        };
        if (p.State != State.Whole || distance > reach)
            return;
        p.Whole = p.Part.Whole && distance > b.Radius * 0.55f;
        Break(p, 0f, b.At, b.Power, b.Radius);
    }

    private void Break(Panel p, float delay, Vector3 from = default, float power = 0f, float radius = 1f)
    {
        float at = _now + delay;
        if (p.State != State.Whole || (p.Waiting && p.BreakAt <= at))
            return;
        if (!p.Waiting)
            _waiting.Add(p);
        p.Waiting = true;
        p.BreakAt = at;
        (p.From, p.Power, p.Radius) = (from, power, radius);
    }

    private Vector3 Thrown(Vector3 at, Vector3 from, float power, float radius)
    {
        Vector3 way = at - from;
        float d = MathF.Max(way.Length(), 0.3f);
        float left = MathF.Max(1f - d / (radius * 1.15f), 0.06f);
        way = way / d + new Vector3(0f, 0.22f, 0f) + Any() * 0.22f;
        return way * (power * left * (0.55f + 0.9f * _random.NextSingle()));
    }

    private Vector3 Any() => new(_random.NextSingle() * 2f - 1f, _random.NextSingle() * 2f - 1f, _random.NextSingle() * 2f - 1f);

    // Their pieces in their places, all of this tick's at once.
    private void Shatter()
    {
        Effects? effects = Systems.Get<Effects>();
        // The more has broken lately, the more of the small pieces are left out: the oldest that make room should
        // lie about already.
        while (_young.Count > 0 && _young.Peek().At < _now - 9f)
            _youngCount -= _young.Dequeue().Count;
        float share = Math.Clamp((0.95f - (float)_youngCount / Pool) / 0.45f, 0.12f, 1f);
        _pieceCount = 0;
        _wholes.Clear();
        foreach (Panel p in _breaking)
        {
            ++Broken;
            p.Entity.Enabled = false;
            if (p.Whole && p.Part.WholeMesh >= 0)
            {
                // (a little smaller than it is: its neighbours stand against it)
                _wholes.Add((_pieceCount, p));
                Vector3 at = p.Center;
                Vector3 v = p.Power > 0f ? Thrown(at, p.From, p.Power, p.Radius) * 0.8f : Any() * 0.15f;
                Add(p, p.Part.WholeMesh, at, p.Turn, (p.Part.Hi - p.Part.Lo) * 0.5f - new Vector3(0.015f), v, Any() * (0.1f + v.Length() * 0.12f));
                continue;
            }
            Cut(p, p.At, p.Turn, share, Vector3.Zero, Vector3.Zero);
            effects?.Broke(p.Center, p.Part.HasGlass, p.Part.Kind);
            if (p.Part.Vehicle && _random.NextSingle() < 0.6f)
                Charge(p.Center, 3.2f, 11f, 0.1f + 0.6f * _random.NextSingle());  // (its tank)
        }
        _breaking.Clear();
        // Those that fell and hit something: their pieces go on from there.
        for (int i = 0; i < _crashed.Count; ++i)
        {
            (Entity body, Panel p) = _crashed[i];
            if (!body.IsAlive || !body.Enabled)
                continue;
            WorldTransform w = body.World;
            Quaternion turn = w.Rotation;
            Vector3 v = Physics.Velocity(body);
            body.Enabled = false;
            p.Power = 0f;
            Cut(p, w.Position - Vector3.Transform((p.Part.Lo + p.Part.Hi) * 0.5f, turn), turn, share, v, Physics.AngularVelocity(body));
            effects?.Broke(w.Position, p.Part.HasGlass, p.Part.Kind);
        }
        _crashed.Clear();
        if (_pieceCount == 0)
            return;
        // (into _loose from _looseNext on, round its end)
        for (int done = 0; done < _pieceCount;)
        {
            int n = Math.Min(_pieceCount - done, Pool - _looseNext);
            Physics.SpawnPieces(_pieces.AsSpan(done, n), _loose.AsSpan(_looseNext, n));
            if (_falling.Count > 0)  // (the oldest bodies stand for new pieces now)
                for (int i = 0; i < n; ++i)
                    _falling.Remove(_loose[_looseNext + i].Id);
            foreach ((int index, Panel p) in _wholes)
                if (index >= done && index < done + n)
                    _falling[_loose[_looseNext + index - done].Id] = p;
            _looseNext = (_looseNext + n) % Pool;
            done += n;
        }
        Loose = Math.Min(Loose + _pieceCount, Pool);
        Spawned += _pieceCount;
        _youngCount += _pieceCount;
        _young.Enqueue((_now, _pieceCount));
    }

    private readonly List<(int Index, Panel Panel)> _wholes = new();  // (among this tick's pieces)

    // Its pieces, from where it is; the smallest left out (share: of them that are made).
    private void Cut(Panel p, Vector3 origin, Quaternion turn, float share, Vector3 velocity, Vector3 spin)
    {
        CityPart.Cut[] cuts = p.Part.Cuts;
        int n = Math.Max((int)MathF.Ceiling(cuts.Length * share), 1);
        for (int i = 0; i < n; ++i)
        {
            Vector3 off = Vector3.Transform(cuts[i].Center, turn), at = origin + off;
            Vector3 v = p.Power > 0f ? Thrown(at, p.From, p.Power, p.Radius) * (cuts[i].Leaf ? 0.5f : 1f) : velocity * 0.9f + Any() * 0.9f;
            Add(p, cuts[i].Mesh, at, turn, cuts[i].Half, v, spin + Any() * MathF.Min(1f + v.Length() * 0.4f, 9f));
        }
    }

    private void Add(Panel p, int mesh, Vector3 at, Quaternion turn, Vector3 half, Vector3 velocity, Vector3 spin)
    {
        if (_pieceCount == _pieces.Length)
            Array.Resize(ref _pieces, _pieces.Length * 2);
        _pieces[_pieceCount++] = new Piece { Position = at, Rotation = turn, Half = half, Mesh = mesh, Tint = p.Tint, Velocity = velocity, AngularVelocity = spin };
    }

    // From the ground up: walls and columns stand on those below or on a slab that holds; a slab lies on them, or
    // hangs between two others that do; too few on a storey, and the rest give way.
    private void FindUnheld(Building b)
    {
        b.Changed = false;
        if (_direct.GetLength(0) < b.W || _direct.GetLength(1) < b.D)
            _direct = new bool[Math.Max(b.W, 10), Math.Max(b.D, 10)];
        for (int f = 0; f < b.Floors; ++f)
        {
            int standing = 0;
            for (int side = 0; side < 4; ++side)
                for (int k = 0; k < (side is 0 or 2 ? b.W : b.D); ++k)
                {
                    (int x, int z) = side switch { 0 => (k, b.D - 1), 1 => (b.W - 1, k), 2 => (k, 0), _ => (0, k) };
                    standing += Hold(b.Walls[f, side, k], f == 0 || Held(b.Walls[f - 1, side, k]) || SlabHolds(b, f - 1, x, z)) ? 1 : 0;
                }
            for (int x = 0; x <= b.W; ++x)
                for (int z = 0; z <= b.D; ++z)
                    standing += Hold(b.Columns[f, x, z], f == 0 || Held(b.Columns[f - 1, x, z]) || SlabHolds(b, f - 1, x - 1, z - 1) || SlabHolds(b, f - 1, x, z - 1) ||
                                                         SlabHolds(b, f - 1, x - 1, z) || SlabHolds(b, f - 1, x, z)) ? 1 : 0;
            if (standing < SupportsNeeded * b.Supports[f])
            {
                for (int side = 0; side < 4; ++side)
                    for (int k = 0; k < b.Walls.GetLength(2); ++k)
                        Hold(b.Walls[f, side, k], false);
                for (int x = 0; x <= b.W; ++x)
                    for (int z = 0; z <= b.D; ++z)
                        Hold(b.Columns[f, x, z], false);
            }
            for (int x = 0; x < b.W; ++x)
                for (int z = 0; z < b.D; ++z)
                    _direct[x, z] = b.Slabs[f, x, z] is { State: State.Whole } &&
                                    (Held(b.Columns[f, x, z]) || Held(b.Columns[f, x + 1, z]) || Held(b.Columns[f, x, z + 1]) || Held(b.Columns[f, x + 1, z + 1]) ||
                                     (z == b.D - 1 && Held(b.Walls[f, 0, x])) || (x == b.W - 1 && Held(b.Walls[f, 1, z])) || (z == 0 && Held(b.Walls[f, 2, x])) ||
                                     (x == 0 && Held(b.Walls[f, 3, z])));
            for (int x = 0; x < b.W; ++x)
                for (int z = 0; z < b.D; ++z)
                {
                    int beside = (x > 0 && _direct[x - 1, z] ? 1 : 0) + (z > 0 && _direct[x, z - 1] ? 1 : 0) + (x < b.W - 1 && _direct[x + 1, z] ? 1 : 0) +
                                 (z < b.D - 1 && _direct[x, z + 1] ? 1 : 0);
                    Hold(b.Slabs[f, x, z], _direct[x, z] || beside >= 2);
                }
        }
        foreach (Panel p in b.OnRoof)
            Hold(p, SlabHolds(b, b.Floors - 1, p.X, p.Z));
    }

    private static bool Held(Panel? p) => p is { Held: true };
    private static bool SlabHolds(Building b, int f, int x, int z) => x >= 0 && z >= 0 && x < b.W && z < b.D && Held(b.Slabs[f, x, z]);

    // (it gives way a moment later, the higher the later)
    private bool Hold(Panel? p, bool on)
    {
        if (p == null)
            return false;
        p.Held = on && p.State == State.Whole;
        if (!on && p.State == State.Whole && !p.Waiting)
        {
            p.Whole = _random.NextSingle() < 0.85f;
            Break(p, 0.05f + 0.035f * p.Floor + 0.22f * _random.NextSingle());
        }
        return p.Held;
    }

    // What falls on a panel wears it down.
    public override void OnUpdate(float dt)
    {
        if (Loose == 0)
            return;
        Effects? effects = Systems.Get<Effects>();
        foreach (Contact c in Physics.Contacts())
        {
            if (c.Speed < 5f)
                continue;
            if (c.Point.Y < 0.6f)
                effects?.Landed(c.Point, c.Speed);
            if (c.Speed > CrashSpeed && _falling.Count > 0 && _crashed.Count < CrashesATick)
            {
                if (_falling.Remove(c.A.Id, out Panel? a))
                    _crashed.Add((c.A, a));
                if (_falling.Remove(c.B.Id, out Panel? b))
                    _crashed.Add((c.B, b));
            }
            if ((!_panelOf.TryGetValue(c.A.Id, out Panel? p) && !_panelOf.TryGetValue(c.B.Id, out p)) || p.State != State.Whole)
                continue;
            float most = p.Part.Kind switch
            {
                PartKind.Ground => float.MaxValue,
                PartKind.Slab => 260f,
                PartKind.Column or PartKind.Corner => 340f,
                PartKind.Wall => 110f,
                PartKind.Thing => p.Part.Vehicle ? 90f : 16f,
                _ => 50f,
            };
            if ((p.Damage += c.Speed) < most)
                continue;
            p.Whole = p.Part is { Whole: true, Vehicle: false };
            Break(p, 0f);
        }
    }

    private void PutBack()
    {
        _rebuild = false;
        _blasts.Clear();
        _waiting.Clear();
        _breaking.Clear();
        _young.Clear();
        _falling.Clear();
        _crashed.Clear();
        for (int i = 0; i < Loose; ++i)
            if (_loose[i].IsAlive)
                _loose[i].Enabled = false;
        foreach (Panel p in _panels)
        {
            if (p.State != State.Whole)
                p.Entity.Enabled = true;
            p.State = State.Whole;
            p.Waiting = p.Whole = false;
            p.Damage = p.Power = 0f;
        }
        foreach (Building b in _buildings.Values)
        {
            b.Broken = 0;
            b.Changed = false;
        }
        Loose = Broken = _youngCount = _looseNext = 0;
        Spawned = 0;
    }
}
