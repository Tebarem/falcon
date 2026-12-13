using System;
using System.Collections.Generic;
using System.Numerics;

namespace Falcon;

/// <summary>A place along a <see cref="Spline"/>: where, which way it runs, which way is up and to
/// its right (Side = Tangent x Up), and how far along it is.</summary>
public struct SplineFrame
{
    public Vector3 Position, Tangent, Up, Side;
    public float Distance;

    /// <summary>A transform for something at this place, its forward (-Z) along the curve, its +X
    /// to the right, +Y up (a copy for a MeshBatch, an entity).</summary>
    public readonly Matrix4x4 Matrix(Vector3 scale = default)
    {
        Vector3 s = scale == default ? Vector3.One : scale;
        Vector3 x = Side * s.X, y = Up * s.Y, z = -Tangent * s.Z;
        return new Matrix4x4(x.X, x.Y, x.Z, 0f, y.X, y.Y, y.Z, 0f, z.X, z.Y, z.Z, 0f, Position.X, Position.Y, Position.Z, 1f);
    }

    /// <summary>A point given across (x, right) and up (y) from this place, and forward (z, along -Z).</summary>
    public readonly Vector3 Point(Vector3 local) => Position + Side * local.X + Up * local.Y - Tangent * local.Z;
}

/// <summary>
/// A smooth curve through points, each with its own tangent (cubic Hermite pieces, so two splines
/// that share an end point and tangent join without a kink): made through points (its tangents
/// found, Catmull-Rom), from a cubic Bézier, or point by point. Measured by length:
/// <see cref="At"/> a distance gives a frame (up kept as near the world's as the curve allows),
/// <see cref="Closest"/> the distance nearest a point. <see cref="SplineMesh"/> bends meshes along one.
/// Changing points needs <see cref="Rebuild"/>.
/// </summary>
public sealed class Spline
{
    /// <summary>A point it passes through, the way it leaves (the tangent: its length shapes the
    /// curve, about the distance to the next point is round).</summary>
    public struct Knot
    {
        public Vector3 Position, Tangent;
        public Knot(Vector3 position, Vector3 tangent) { Position = position; Tangent = tangent; }
    }

    private const int Samples = 32;  // length samples per piece

    public readonly List<Knot> Knots = new();
    /// <summary>The last point joins back to the first.</summary>
    public bool Closed;

    private float[] _lengths = Array.Empty<float>();  // the length at each sample
    private float _length;

    public Spline() { }

    public Spline(IEnumerable<Knot> knots, bool closed = false)
    {
        Knots.AddRange(knots);
        Closed = closed;
        Rebuild();
    }

    /// <summary>A curve through points, its tangents found from their neighbours (Catmull-Rom).</summary>
    public static Spline Through(IReadOnlyList<Vector3> points, bool closed = false)
    {
        var s = new Spline { Closed = closed };
        int n = points.Count;
        for (int i = 0; i < n; ++i)
        {
            Vector3 before = i > 0 ? points[i - 1] : closed ? points[n - 1] : points[i];
            Vector3 after = i < n - 1 ? points[i + 1] : closed ? points[0] : points[i];
            Vector3 t = (after - before) * (i > 0 && i < n - 1 || closed ? 0.5f : 1f);
            s.Knots.Add(new Knot(points[i], t));
        }
        s.Rebuild();
        return s;
    }

    /// <summary>A cubic Bézier: from p0 towards p1, from p2 into p3.</summary>
    public static Spline Bezier(Vector3 p0, Vector3 p1, Vector3 p2, Vector3 p3) =>
        new([new Knot(p0, 3f * (p1 - p0)), new Knot(p3, 3f * (p3 - p2))]);

    /// <summary>From <paramref name="from"/> leaving along <paramref name="direction"/> to
    /// <paramref name="to"/>, as round as the two allow (a circular arc when they are level): the
    /// way a track or road is drawn on from the end of the last.</summary>
    public static Spline Arc(Vector3 from, Vector3 direction, Vector3 to)
    {
        Vector3 chord = to - from;
        float d = chord.Length();
        Vector3 a = direction.LengthSquared() > 1e-10f ? Vector3.Normalize(direction) : chord / MathF.Max(d, 1e-6f);
        Vector3 u = d > 1e-6f ? chord / d : a;
        Vector3 b = 2f * Vector3.Dot(u, a) * u - a;  // (the chord's mirror of the start's direction)
        float angle = MathF.Acos(Math.Clamp(Vector3.Dot(a, b), -1f, 1f));
        float handle = angle < 1e-3f ? d / 3f : d * 4f / 3f * MathF.Tan(angle / 4f) / MathF.Max(2f * MathF.Sin(angle / 2f), 1e-6f);
        return new([new Knot(from, a * handle * 3f), new Knot(to, b * handle * 3f)]);
    }

    public int Pieces => Knots.Count < 2 ? 0 : Closed ? Knots.Count : Knots.Count - 1;

    /// <summary>Its length (m).</summary>
    public float Length => _length;

    /// <summary>Measures it again after its knots changed.</summary>
    public void Rebuild()
    {
        int pieces = Pieces;
        _lengths = new float[pieces * Samples + 1];
        float total = 0f;
        Vector3 last = pieces > 0 ? Point(0, 0f) : default;
        for (int p = 0; p < pieces; ++p)
            for (int i = 1; i <= Samples; ++i)
            {
                Vector3 at = Point(p, i / (float)Samples);
                total += Vector3.Distance(last, at);
                _lengths[p * Samples + i] = total;
                last = at;
            }
        _length = total;
    }

    /// <summary>A point a share t (0..1) along a piece.</summary>
    public Vector3 Point(int piece, float t)
    {
        Knot a = Knots[piece], b = Knots[(piece + 1) % Knots.Count];
        float t2 = t * t, t3 = t2 * t;
        return (2f * t3 - 3f * t2 + 1f) * a.Position + (t3 - 2f * t2 + t) * a.Tangent + (-2f * t3 + 3f * t2) * b.Position + (t3 - t2) * b.Tangent;
    }

    /// <summary>The curve's direction (not of unit length) a share t along a piece.</summary>
    public Vector3 Derivative(int piece, float t)
    {
        Knot a = Knots[piece], b = Knots[(piece + 1) % Knots.Count];
        float t2 = t * t;
        return (6f * t2 - 6f * t) * a.Position + (3f * t2 - 4f * t + 1f) * a.Tangent + (-6f * t2 + 6f * t) * b.Position + (3f * t2 - 2f * t) * b.Tangent;
    }

    // The piece and its share for a distance along.
    private (int Piece, float T) Find(float distance)
    {
        int pieces = Pieces;
        if (pieces == 0)
            return (0, 0f);
        if (Closed && _length > 0f)
            distance = ((distance % _length) + _length) % _length;
        distance = Math.Clamp(distance, 0f, _length);
        int lo = 0, hi = _lengths.Length - 1;
        while (hi - lo > 1)
        {
            int mid = (lo + hi) >> 1;
            if (_lengths[mid] <= distance)
                lo = mid;
            else
                hi = mid;
        }
        float span = _lengths[hi] - _lengths[lo];
        float share = span > 1e-9f ? (distance - _lengths[lo]) / span : 0f;
        float sample = lo + share;
        int piece = Math.Min((int)(sample / Samples), pieces - 1);
        return (piece, (sample - piece * Samples) / Samples);
    }

    /// <summary>The frame <paramref name="distance"/> metres along (closed: round and round; open:
    /// held at its ends).</summary>
    public SplineFrame At(float distance)
    {
        if (Pieces == 0)
            return new SplineFrame { Position = Knots.Count > 0 ? Knots[0].Position : default, Tangent = -Vector3.UnitZ, Up = Vector3.UnitY, Side = Vector3.UnitX };
        (int piece, float t) = Find(distance);
        Vector3 d = Derivative(piece, t);
        Vector3 tangent = d.LengthSquared() > 1e-12f ? Vector3.Normalize(d) : -Vector3.UnitZ;
        Vector3 side = Vector3.Cross(tangent, Vector3.UnitY);
        side = side.LengthSquared() > 1e-8f ? Vector3.Normalize(side) : Vector3.UnitX;
        return new SplineFrame
        {
            Position = Point(piece, t), Tangent = tangent, Side = side, Up = Vector3.Cross(side, tangent),
            Distance = Math.Clamp(distance, 0f, _length),
        };
    }

    /// <summary>The distance along it nearest a point, and how far the point is from it.</summary>
    public float Closest(Vector3 point, out float away)
    {
        int pieces = Pieces;
        float best = float.MaxValue, bestT = 0f;
        int bestPiece = 0;
        for (int p = 0; p < pieces; ++p)
            for (int i = 0; i <= Samples; ++i)
            {
                float d = Vector3.DistanceSquared(Point(p, i / (float)Samples), point);
                if (d < best)
                    (best, bestPiece, bestT) = (d, p, i / (float)Samples);
            }
        // Narrowed down by halving steps about the best sample.
        float step = 0.5f / Samples;
        for (int k = 0; k < 12 && pieces > 0; ++k, step *= 0.5f)
            foreach (float t in stackalloc float[2] { bestT - step, bestT + step })
            {
                float c = Math.Clamp(t, 0f, 1f);
                float d = Vector3.DistanceSquared(Point(bestPiece, c), point);
                if (d < best)
                    (best, bestT) = (d, c);
            }
        away = MathF.Sqrt(best);
        if (pieces == 0)
            return 0f;
        float sample = bestPiece * Samples + bestT * Samples;
        int lo = Math.Min((int)sample, _lengths.Length - 2);
        return _lengths[lo] + (_lengths[lo + 1] - _lengths[lo]) * (sample - lo);
    }

    /// <summary>Frames every <paramref name="step"/> metres from start to end (its end included):
    /// where copies of a piece go (a sleeper, a post, a short length of rail for a MeshBatch).</summary>
    public int Frames(float step, List<SplineFrame> into, float start = 0f, float end = float.MaxValue)
    {
        end = MathF.Min(end, _length);
        int n = 0;
        if (step <= 0f || end < start)
            return 0;
        for (float d = start; d < end - step * 0.01f; d += step, ++n)
            into.Add(At(d));
        into.Add(At(end));
        return n + 1;
    }
}

/// <summary>
/// Meshes bent along a <see cref="Spline"/>. A source mesh runs along its -Z, from z 0 to z -length,
/// its x across to the right and y up; <see cref="Bend"/> lays it along the curve (stretched to a
/// length or at its own), <see cref="Repeat"/> copies it end to end along the whole curve (stretched a
/// little so whole copies fit) and <see cref="Extrude"/> sweeps a profile. The results feed a
/// <see cref="Falcon.Level.LiveMesh"/> (drawn with shadows and GI, with a collider) or a
/// <see cref="Mesh"/>.
/// </summary>
public static class SplineMesh
{
    /// <summary>The source's vertices laid along the spline from <paramref name="start"/> (m), its
    /// length <paramref name="sourceLength"/> stretched to <paramref name="length"/> (0: as it is).
    /// Normals turn with it; positions and normals are added to the lists.</summary>
    public static void Bend(Spline spline, ReadOnlySpan<Vector3> positions, ReadOnlySpan<Vector3> normals, float sourceLength,
                            float start, float length, List<Vector3> outPositions, List<Vector3> outNormals)
    {
        float scale = length > 0f && sourceLength > 0f ? length / sourceLength : 1f;
        for (int i = 0; i < positions.Length; ++i)
        {
            Vector3 p = positions[i];
            SplineFrame f = spline.At(start - p.Z * scale);
            outPositions.Add(f.Position + f.Side * p.X + f.Up * p.Y);
            if (i < normals.Length)
            {
                Vector3 n = normals[i];
                Vector3 bent = f.Side * n.X + f.Up * n.Y - f.Tangent * (n.Z / scale);
                outNormals.Add(bent.LengthSquared() > 1e-12f ? Vector3.Normalize(bent) : f.Up);
            }
        }
    }

    /// <summary>Whole copies of the source end to end along the spline (each stretched alike so they
    /// fill it); positions, normals, UVs (copied) and indices added to the lists. The copies made.</summary>
    public static int Repeat(Spline spline, ReadOnlySpan<Vector3> positions, ReadOnlySpan<Vector3> normals, ReadOnlySpan<Vector2> uvs,
                             ReadOnlySpan<uint> indices, float sourceLength, List<Vector3> outPositions, List<Vector3> outNormals,
                             List<Vector2> outUvs, List<uint> outIndices)
    {
        if (sourceLength <= 0f || spline.Length <= 0f)
            return 0;
        int copies = Math.Max(1, (int)MathF.Round(spline.Length / sourceLength));
        float each = spline.Length / copies;
        for (int c = 0; c < copies; ++c)
        {
            uint first = (uint)outPositions.Count;
            Bend(spline, positions, normals, sourceLength, c * each, each, outPositions, outNormals);
            for (int i = 0; i < uvs.Length; ++i)
                outUvs.Add(uvs[i]);
            foreach (uint i in indices)
                outIndices.Add(first + i);
        }
        return copies;
    }

    /// <summary>A profile (x across to the right, y up; in order round it, counter-clockwise seen
    /// looking along the curve) swept along the spline, a ring every <paramref name="step"/> metres,
    /// at an offset (x, y) from the curve; shaded flat round its corners when
    /// <paramref name="smooth"/> is false. UVs run across the profile (u) and along it in metres
    /// over <paramref name="uvLength"/> (v).</summary>
    public static void Extrude(Spline spline, ReadOnlySpan<Vector2> profile, float step, bool closedProfile, bool smooth,
                               List<Vector3> outPositions, List<Vector3> outNormals, List<Vector2> outUvs, List<uint> outIndices,
                               Vector2 offset = default, float uvLength = 1f)
    {
        int n = profile.Length;
        if (n < 2 || spline.Length <= 0f)
            return;
        int edges = closedProfile ? n : n - 1;
        var frames = new List<SplineFrame>();
        spline.Frames(MathF.Max(step, 0.01f), frames);
        // The profile's edge normals (outward: to the right of each edge going round).
        Span<Vector2> edgeNormal = stackalloc Vector2[edges];
        Span<float> across = stackalloc float[edges + 1];
        for (int e = 0; e < edges; ++e)
        {
            Vector2 d = profile[(e + 1) % n] - profile[e];
            edgeNormal[e] = d.LengthSquared() > 1e-12f ? Vector2.Normalize(new Vector2(d.Y, -d.X)) : Vector2.UnitY;
            across[e + 1] = across[e] + d.Length();
        }
        int perRing = smooth ? n + (closedProfile ? 1 : 0) : edges * 2;
        foreach (SplineFrame f in frames)
        {
            for (int k = 0; k < perRing; ++k)
            {
                int point, edge;
                if (smooth)
                    (point, edge) = (k % n, -1);
                else
                    (point, edge) = ((k / 2 + (k & 1)) % n, k / 2);
                Vector2 q = profile[point] + offset;
                Vector2 normal2;
                if (edge >= 0)
                    normal2 = edgeNormal[edge];
                else
                {
                    Vector2 before = closedProfile || point > 0 ? edgeNormal[(point - 1 + edges) % edges] : edgeNormal[0];
                    Vector2 after = point < edges ? edgeNormal[point] : edgeNormal[edges - 1];
                    Vector2 sum = before + after;
                    normal2 = sum.LengthSquared() > 1e-12f ? Vector2.Normalize(sum) : after;
                }
                outPositions.Add(f.Position + f.Side * q.X + f.Up * q.Y);
                outNormals.Add(Vector3.Normalize(f.Side * normal2.X + f.Up * normal2.Y));
                float u = edge >= 0 ? across[edge + (k & 1)] : k < n ? across[Math.Min(point, edges)] : across[edges];
                outUvs.Add(new Vector2(u / MathF.Max(across[edges], 1e-6f), f.Distance / MathF.Max(uvLength, 1e-6f)));
            }
        }
        uint first = (uint)(outPositions.Count - frames.Count * perRing);
        for (int r = 0; r + 1 < frames.Count; ++r)
            for (int e = 0; e < edges; ++e)
            {
                uint a0, a1;
                if (smooth)
                    (a0, a1) = ((uint)e, (uint)(e + 1 < perRing ? e + 1 : 0));
                else
                    (a0, a1) = ((uint)(e * 2), (uint)(e * 2 + 1));
                uint ring = first + (uint)(r * perRing), next = ring + (uint)perRing;
                // (counter-clockwise from outside: the edge from a0 to a1 with the curve running on)
                outIndices.Add(ring + a0); outIndices.Add(next + a0); outIndices.Add(next + a1);
                outIndices.Add(ring + a0); outIndices.Add(next + a1); outIndices.Add(ring + a1);
            }
    }
}
