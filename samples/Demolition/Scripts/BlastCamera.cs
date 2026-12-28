using System;
using System.Numerics;
using Falcon;

namespace Demolition;

/// <summary>Looks at the city from around a place in it: drag with the right mouse button to orbit, the wheel for nearer
/// and farther, W, A, S and D to move the place about. Explosions shake it.</summary>
public sealed class BlastCamera : GameSystem
{
    /// <summary>How much it shakes now (it settles by itself).</summary>
    public static float Shake;

    private Entity _camera;
    /// <summary>The place it looks at.</summary>
    public static Vector3 Target { get; private set; }

    private static float s_yaw, s_pitch, s_distance;
    private float _time;

    public static void Look(Vector3 target, float yaw, float pitch, float distance)
    {
        Target = target;
        (s_yaw, s_pitch, s_distance) = (yaw, pitch, distance);
    }

    public override void OnStart()
    {
        Shake = 0f;
        Look(new Vector3(-20f, 11f, -28f), 1.22f, 0.17f, 86f);  // (across the park)
        _camera = Ecs.Create();
        Ecs.Set(_camera, WorldTransform.From(new Vector3(0f, 20f, 50f), Quaternion.Identity, Vector3.One));
        Ecs.Set(_camera, new CameraComponent { fov = 58f, nearClip = 0.1f, flags = 1 });
        Ecs.Set(_camera, new AudioListener { gain = 1f });
        _camera.Name = "Camera";
        Camera.SetMain(_camera);
    }

    public override void OnPreRender(float dt)
    {
        if (!_camera.IsAlive)
            return;
        dt = Time.UnscaledDelta;  // (slow motion slows the pieces, not the hand)
        if (Input.IsDown(MouseButton.Right))
        {
            s_yaw -= Input.MouseDelta.X * 0.005f;
            s_pitch = Math.Clamp(s_pitch + Input.MouseDelta.Y * 0.005f, -0.15f, 1.5f);
        }
        s_distance = Math.Clamp(s_distance * MathF.Pow(0.9f, Input.MouseWheel), 4f, 260f);
        Quaternion turn = Quaternion.CreateFromAxisAngle(Vector3.UnitY, s_yaw);
        var walk = new Vector3((Input.IsDown(Key.D) ? 1f : 0f) - (Input.IsDown(Key.A) ? 1f : 0f), 0f,
                               (Input.IsDown(Key.S) ? 1f : 0f) - (Input.IsDown(Key.W) ? 1f : 0f));
        Vector3 to = Target + Vector3.Transform(walk, turn) * (MathF.Max(s_distance, 14f) * 0.6f * dt);
        Target = Vector3.Clamp(to, new Vector3(-126f, 1f, -126f), new Vector3(126f, 40f, 126f));
        Quaternion look = turn * Quaternion.CreateFromAxisAngle(Vector3.UnitX, -s_pitch);
        Vector3 at = Target + Vector3.Transform(Vector3.UnitZ, look) * s_distance;
        at.Y = MathF.Max(at.Y, 0.6f);
        Shake *= MathF.Exp(-2.6f * dt);
        _time += dt;
        float s = Shake * 0.02f;
        look *= Quaternion.CreateFromYawPitchRoll(s * MathF.Sin(_time * 43f), s * MathF.Sin(_time * 37f + 1f), s * 0.6f * MathF.Sin(_time * 29f + 2f));
        Ecs.Set(_camera, WorldTransform.From(at, look, Vector3.One));
    }
}
