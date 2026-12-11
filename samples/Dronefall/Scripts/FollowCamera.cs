using System;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// The third-person camera: it orbits the player with the mouse (the wheel moves it in and out),
/// follows a little behind the motion, and stays above the ground. It makes its own camera entity
/// (with the audio listener) when the game starts. A frame's business, not the simulation's:
/// the player's controls only read <see cref="Yaw"/>.
/// </summary>
public sealed class FollowCamera : GameSystem
{
    /// <summary>Where the camera looks: radians about +Y, 0 along -Z.</summary>
    public static float Yaw;

    /// <summary>How far it looks down, radians.</summary>
    public static float Pitch = 0.42f;

    public static float Distance = 8.5f;

    /// <summary>A shake, 0..1 (a hit, an explosion): it dies away by itself.</summary>
    public static float Shake;

    private const float Sensitivity = 0.0026f, MinDistance = 4f, MaxDistance = 15f;

    private Entity _camera;
    private Vector3 _focus;
    private bool _placed;

    public override int Order => 100;  // (after the game's own systems)

    public override void OnStart()
    {
        _camera = Ecs.Create();
        Ecs.Set(_camera, WorldTransform.From(new Vector3(0f, 6f, 10f), Quaternion.Identity, Vector3.One));
        Ecs.Set(_camera, new CameraComponent { fov = 62f, nearClip = 0.1f, flags = 1 });
        Ecs.Set(_camera, new AudioListener { gain = 1f });
        _camera.Name = "Camera";
        Camera.SetMain(_camera);
        _placed = false;
        Shake = 0f;
    }

    // Once the frame's transforms are final: the camera looks at where the player is drawn.
    public override void OnPreRender(float dt)
    {
        PlayerView? player = DronefallGame.View;
        if (!_camera.IsAlive || player == null)
            return;
        if (Run.State == RunState.Title)
            Yaw += Time.UnscaledDelta * 0.12f;  // (a slow look round the arena behind the title)
        if (Demo.On && Run.State == RunState.Playing && DronefallGame.Player is { } pilot)
        {
            // The game playing itself: the camera comes round behind where the pilot is going.
            float turn = MathF.IEEERemainder(pilot.Yaw - Yaw, MathF.Tau);
            Yaw += turn * (1f - MathF.Exp(-1.2f * Time.UnscaledDelta));
        }
        else if (Input.MouseLocked)
        {
            Vector2 mouse = Input.MouseDelta;
            Yaw -= mouse.X * Sensitivity;
            Pitch = Math.Clamp(Pitch + mouse.Y * Sensitivity, -0.1f, 1.25f);
            Distance = Math.Clamp(Distance - Input.MouseWheel * 0.8f, MinDistance, MaxDistance);
        }

        Vector3 target = player.Shown + new Vector3(0f, 1.25f, 0f);
        float real = Time.UnscaledDelta;
        _focus = _placed ? Vector3.Lerp(_focus, target, 1f - MathF.Exp(-16f * real)) : target;
        _placed = true;

        (float sy, float cy) = MathF.SinCos(Yaw);
        (float sp, float cp) = MathF.SinCos(Pitch);
        var forward = new Vector3(-sy * cp, -sp, -cy * cp);
        Vector3 at = _focus - forward * Distance;
        float ground = Terrain.HeightAt(at.X, at.Z);
        if (!float.IsNaN(ground) && at.Y < ground + 0.5f)
            at.Y = ground + 0.5f;

        if (Shake > 0.001f)
        {
            float t = (float)Time.Total * 37f;
            at += new Vector3(MathF.Sin(t * 1.3f), MathF.Sin(t * 1.7f + 1f), MathF.Sin(t * 2.1f + 2f)) * (Shake * Shake * 0.35f);
            Shake *= MathF.Exp(-6f * real);
        }
        // Looking at the focus from there (the ground may have lifted it).
        Vector3 look = Vector3.Normalize(_focus - at);
        float yaw = MathF.Atan2(-look.X, -look.Z), pitch = MathF.Asin(Math.Clamp(look.Y, -1f, 1f));
        _camera.World = WorldTransform.From(at, Quaternion.CreateFromYawPitchRoll(yaw, pitch, 0f), Vector3.One);
    }
}
