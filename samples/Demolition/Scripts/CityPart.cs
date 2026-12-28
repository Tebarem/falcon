using System;
using System.Collections.Generic;
using System.Globalization;
using System.Numerics;
using Falcon;

namespace Demolition;

internal enum PartKind { Wall, Corner, Column, Slab, Parapet, RoofThing, Thing, Leaves, Ground }

/// <summary>One of the city's parts (a window bay, a slab, a car) and what it breaks into, as Tools/build_scene.py
/// cut it: each piece is a mesh of the scene, in its place within the part.</summary>
internal sealed class CityPart
{
    public struct Cut
    {
        public int Mesh;
        public Vector3 Center, Half;
        public bool Glass, Leaf;
    }

    public required string Name;
    public PartKind Kind;
    public bool Whole;             // can be thrown as it is
    public int WholeMesh = -1;     // (that of all of it, about its box's middle)
    public bool HasGlass, Vehicle;
    public Vector3 Lo, Hi;         // its box
    public Cut[] Cuts = [];        // the largest first

    /// <summary>All of them, by their meshes' numbers.</summary>
    public static Dictionary<int, CityPart> Load()
    {
        var all = new Dictionary<int, CityPart>();
        foreach (string line in CityParts.All.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
        {
            string[] f = line.Split('|');
            float[] box = Numbers(f[3]);
            var part = new CityPart
            {
                Name = f[0],
                Kind = f[1] switch
                {
                    "wall" => PartKind.Wall, "corner" => PartKind.Corner, "column" => PartKind.Column, "slab" => PartKind.Slab,
                    "parapet" => PartKind.Parapet, "roofthing" => PartKind.RoofThing, "leaves" => PartKind.Leaves, "ground" => PartKind.Ground,
                    _ => PartKind.Thing,
                },
                Whole = f[2] == "1",
                Lo = new(box[0], box[1], box[2]),
                Hi = new(box[3], box[4], box[5]),
            };
            part.Vehicle = part.Name is "Car" or "Hatch" or "Van";
            if (part.Kind != PartKind.Leaves)
                part.WholeMesh = Scene.FindMesh(part.Name + ".all");
            string[] cuts = f[4].Split(';');
            part.Cuts = new Cut[cuts.Length];
            for (int i = 0; i < cuts.Length; ++i)
            {
                float[] v = Numbers(cuts[i][1..]);
                part.Cuts[i] = new Cut
                {
                    Mesh = Scene.FindMesh($"{part.Name}.{i}"), Center = new(v[0], v[1], v[2]), Half = new(v[3], v[4], v[5]),
                    Glass = cuts[i][0] == 'g', Leaf = cuts[i][0] == 'l',
                };
                part.HasGlass |= part.Cuts[i].Glass;
            }
            if (part.Kind == PartKind.Leaves)  // (no collider: the box of its pieces)
                foreach (Cut c in part.Cuts)
                {
                    part.Lo = part.Lo == part.Hi ? c.Center - c.Half : Vector3.Min(part.Lo, c.Center - c.Half);
                    part.Hi = Vector3.Max(part.Hi, c.Center + c.Half);
                }
            int mesh = Scene.FindMesh(part.Name);
            if (mesh >= 0)
                all[mesh] = part;
        }
        return all;
    }

    private static float[] Numbers(string s) => Array.ConvertAll(s.Split(','), v => float.Parse(v, CultureInfo.InvariantCulture));
}
