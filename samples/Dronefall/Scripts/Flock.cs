using System;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// A set of small moving things (bolts, shots, shards) as arrays: slots 0 to <see cref="Count"/>,
/// the last one taking the place of one that goes. What each array means beyond where a thing is
/// and was is its user's business.
/// </summary>
public sealed class Flock
{
    public readonly int Max;
    public int Count { get; private set; }

    public readonly float[] X, Y, Z, PrevX, PrevY, PrevZ, VelX, VelY, VelZ, Power;
    public readonly int[] Life, Extra;
    public readonly uint[] Tag;

    /// <summary>The view's own: the entity that shows each (invalid until the view makes it).</summary>
    public readonly Entity[] Shown;

    /// <summary>Called for each slot that empties: the view takes its entity back.</summary>
    public Action<int>? Emptied;

    public Flock(int max)
    {
        Max = max;
        X = new float[max];
        Y = new float[max];
        Z = new float[max];
        PrevX = new float[max];
        PrevY = new float[max];
        PrevZ = new float[max];
        VelX = new float[max];
        VelY = new float[max];
        VelZ = new float[max];
        Power = new float[max];
        Life = new int[max];
        Extra = new int[max];
        Tag = new uint[max];
        Shown = new Entity[max];
    }

    /// <summary>Its slot, or -1 when there is no room.</summary>
    public int Add(Vector3 at, Vector3 velocity, int life, float power = 0f, int extra = 0)
    {
        if (Count >= Max)
            return -1;
        int i = Count++;
        X[i] = PrevX[i] = at.X;
        Y[i] = PrevY[i] = at.Y;
        Z[i] = PrevZ[i] = at.Z;
        VelX[i] = velocity.X;
        VelY[i] = velocity.Y;
        VelZ[i] = velocity.Z;
        Life[i] = life;
        Power[i] = power;
        Extra[i] = extra;
        Tag[i] = 0;
        Shown[i] = default;
        return i;
    }

    /// <summary>Where it is becomes where it was, and it moves a tick along its velocity.</summary>
    public void Advance(int i)
    {
        PrevX[i] = X[i];
        PrevY[i] = Y[i];
        PrevZ[i] = Z[i];
        X[i] += VelX[i] * Time.TickDelta;
        Y[i] += VelY[i] * Time.TickDelta;
        Z[i] += VelZ[i] * Time.TickDelta;
    }

    public void RemoveAt(int i)
    {
        Emptied?.Invoke(i);
        int last = --Count;
        if (i == last)
            return;
        X[i] = X[last];
        Y[i] = Y[last];
        Z[i] = Z[last];
        PrevX[i] = PrevX[last];
        PrevY[i] = PrevY[last];
        PrevZ[i] = PrevZ[last];
        VelX[i] = VelX[last];
        VelY[i] = VelY[last];
        VelZ[i] = VelZ[last];
        Power[i] = Power[last];
        Life[i] = Life[last];
        Extra[i] = Extra[last];
        Tag[i] = Tag[last];
        Shown[i] = Shown[last];
    }

    public void Clear()
    {
        for (int i = 0; i < Count; ++i)
            Emptied?.Invoke(i);
        Count = 0;
    }

    /// <summary>Where it is drawn: between its last two ticks.</summary>
    public Vector3 At(int i, float alpha) => new(
        PrevX[i] + (X[i] - PrevX[i]) * alpha,
        PrevY[i] + (Y[i] - PrevY[i]) * alpha,
        PrevZ[i] + (Z[i] - PrevZ[i]) * alpha);
}
