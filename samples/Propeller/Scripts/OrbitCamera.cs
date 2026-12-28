using System;
using System.Numerics;
using Falcon;

namespace Propeller;

/// <summary>Looks at the tub from around it: drag with the right mouse button to orbit, the wheel for nearer and farther.</summary>
public sealed class OrbitCamera : GameSystem
{
    private Entity _camera;
    private float _yaw = 0.5f, _pitch = 0.75f, _distance = 34f;

    public override void OnStart()
    {
        _camera = Ecs.Create();
        Ecs.Set(_camera, WorldTransform.From(new Vector3(0f, 20f, 30f), Quaternion.Identity, Vector3.One));
        Ecs.Set(_camera, new CameraComponent { fov = 55f, nearClip = 0.1f, flags = 1 });
        Ecs.Set(_camera, new AudioListener { gain = 1f });
        _camera.Name = "Camera";
        Camera.SetMain(_camera);
    }

    public override void OnPreRender(float dt)
    {
        if (!_camera.IsAlive)
            return;
        if (Input.IsDown(MouseButton.Right))
        {
            _yaw -= Input.MouseDelta.X * 0.005f;
            _pitch = Math.Clamp(_pitch + Input.MouseDelta.Y * 0.005f, 0.05f, 1.5f);
        }
        _distance = Math.Clamp(_distance * MathF.Pow(0.9f, Input.MouseWheel), 6f, 80f);
        Quaternion look = Quaternion.CreateFromAxisAngle(Vector3.UnitY, _yaw) * Quaternion.CreateFromAxisAngle(Vector3.UnitX, -_pitch);
        Vector3 at = new Vector3(0f, 3f, 0f) + Vector3.Transform(Vector3.UnitZ, look) * _distance;
        Ecs.Set(_camera, WorldTransform.From(at, look, Vector3.One));
    }
}
