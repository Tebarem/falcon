using Falcon;

namespace Dronefall;

/// <summary>Something tall in the arena (a pylon, a boulder): drones steer around the circle of
/// this radius about it. Tools/build_scene.py puts one on each such prop.</summary>
public sealed class Obstacle : Component
{
    [Property(Tooltip = "How far from its middle drones keep (m)")] public float Radius = 1f;
}
