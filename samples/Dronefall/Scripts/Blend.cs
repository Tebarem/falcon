using System;
using Falcon;

namespace Dronefall;

/// <summary>
/// The simulation runs in ticks (60 a second), frames as fast as they can. What is drawn sits
/// between the last two ticks: <see cref="Alpha"/> says how far (0: the tick before, 1: the last),
/// and the views (PlayerView, the horde's) place what they show there, so motion is smooth at any
/// frame rate.
/// </summary>
public sealed class Blend : GameSystem
{
    public static float Alpha { get; private set; } = 1f;

    private static float s_sinceTick;

    public override int Order => -100;  // (before the views read it)

    public override void OnFixedUpdate(float dt) => s_sinceTick = 0f;

    public override void OnUpdate(float dt)
    {
        s_sinceTick += dt;
        Alpha = Math.Clamp(s_sinceTick / Time.TickDelta, 0f, 1f);
    }
}
