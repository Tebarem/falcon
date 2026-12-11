using System.Collections.Generic;
using System.Numerics;

namespace Dronefall;

/// <summary>Something that happened in a tick and is worth a sound, a flash or a shake.</summary>
public enum Cue : byte
{
    DroneDown,
    BruteDown,
    SpitterDown,
    Hit,        // a bolt struck a drone
    SawCut,
    ArcStrike,  // lightning landed on a drone
    Bolt,       // the weapons firing
    Arc,
    Pulse,
    Spit,       // a Spitter firing
    Launch,     // the Carrier letting Gnats out
    CarrierArrives,
    CarrierDown,
    Hurt,       // the player
    Dash,
    Pickup,
    LevelUp,
    Pick,
    Down,
    Won,
}

/// <summary>
/// What the simulation says happened, for Effects to show and sound. The simulation only adds
/// to the list (it never reads it back, so effects cannot change a run); Effects empties it each
/// frame.
/// </summary>
public static class Feedback
{
    public static readonly List<(Cue Cue, Vector3 At)> Cues = new();

    public static void Add(Cue cue, Vector3 at)
    {
        if (Cues.Count < 512)  // (nobody listening: it does not grow for ever)
            Cues.Add((cue, at));
    }
}
