using System;
using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>The place the game is played in, as the scene's builder made it
/// (Tools/build_scene.py: keep the numbers here the same as its).</summary>
public static class Arena
{
    /// <summary>The floor inside the cliffs, metres from the middle.</summary>
    public const float Radius = 50f;

    /// <summary>What drones fly around: the scene's Obstacle components, as circles.</summary>
    public static readonly List<(float X, float Z, float R)> Obstacles = new();

    private const int Cells = 128;  // one metre each, the whole terrain
    private const float Half = Cells * 0.5f;
    private static float[] s_heights = Array.Empty<float>();

    /// <summary>Reads the scene once, when the game starts: the ground's heights on a metre grid
    /// (hundreds of drones ask for the ground under them every tick) and the obstacles. False
    /// while the terrain is still loading (a game run by itself starts before its tiles are in;
    /// in the editor they always are): ask again next frame.</summary>
    public static bool Build()
    {
        var heights = new float[(Cells + 1) * (Cells + 1)];
        for (int j = 0; j <= Cells; ++j)
            for (int i = 0; i <= Cells; ++i)
            {
                // (the terrain's last row and column of samples end just inside its edge)
                float h = Terrain.HeightAt(Math.Min(i - Half, Half - 0.01f), Math.Min(j - Half, Half - 0.01f));
                if (float.IsNaN(h))
                    return false;
                heights[j * (Cells + 1) + i] = h;
            }
        s_heights = heights;
        Obstacles.Clear();
        var found = new List<Obstacle>();
        ScriptComponents.All(found);
        foreach (Obstacle o in found)
        {
            Vector3 at = o.Entity.Position;
            Obstacles.Add((at.X, at.Z, o.Radius));
        }
        Obstacles.Sort((a, b) => a.X != b.X ? a.X.CompareTo(b.X) : a.Z.CompareTo(b.Z));  // (the same order every run)
        return true;
    }

    /// <summary>The ground's height at a point, from the grid.</summary>
    public static float Height(float x, float z)
    {
        if (s_heights.Length == 0)
            return 0f;
        float fx = Math.Clamp(x + Half, 0f, Cells - 0.001f), fz = Math.Clamp(z + Half, 0f, Cells - 0.001f);
        int i = (int)fx, j = (int)fz;
        float tx = fx - i, tz = fz - j;
        int at = j * (Cells + 1) + i;
        float a = s_heights[at] + (s_heights[at + 1] - s_heights[at]) * tx;
        float b = s_heights[at + Cells + 1] + (s_heights[at + Cells + 2] - s_heights[at + Cells + 1]) * tx;
        return a + (b - a) * tz;
    }

    public static Vector3 OnGround(float x, float z, float above = 0f) => new(x, Height(x, z) + above, z);
}
