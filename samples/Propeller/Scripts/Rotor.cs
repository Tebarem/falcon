using System;
using System.Numerics;
using Falcon;

namespace Propeller;

/// <summary>
/// The propeller: a kinematic body (nothing stops it) that turns a little every physics step and
/// throws what lies in the tub about. Its shapes are made here, one box a blade; what is seen of
/// it, "Blades", turns smoothly between the steps.
/// </summary>
public sealed class Rotor : Component
{
    [Property(Tooltip = "Turning speed (radians a second)")] public float Speed = 1.5f;

    /// <summary>The scene's propeller.</summary>
    public static Rotor? Current { get; private set; }

    // As in Tools/build_scene.py.
    private const int Blades = 3;
    private const float Pitch = -35f * MathF.PI / 180f, Middle = 6.2f;
    private static readonly Vector3 s_blade = new(10.6f, 0.3f, 2f), s_hub = new(1.6f, 1.2f, 1.6f);

    private Entity _seen;
    private float _angle, _before, _sinceStep, _speed;

    public override void OnStart()
    {
        Current = this;
        _seen = Entity.Find("Blades");
        _speed = Speed;
        Physics.ClearShapes(Entity);
        Physics.AddShape(Entity, ShapeKind.Box, s_hub);
        for (int i = 0; i < Blades; ++i)
        {
            Quaternion turn = Quaternion.CreateFromAxisAngle(Vector3.UnitY, MathF.Tau * i / Blades);
            Physics.AddShape(Entity, ShapeKind.Box, s_blade, Vector3.Transform(new Vector3(Middle, 0, 0), turn),
                             turn * Quaternion.CreateFromAxisAngle(Vector3.UnitX, Pitch));
        }
    }

    public override void OnFixedUpdate(float dt)
    {
        _speed += Math.Clamp(Speed - _speed, -2f * dt, 2f * dt);  // (up to speed, not at once)
        _before = _angle;
        _angle += _speed * dt;
        _sinceStep = 0f;
        Entity.Rotation = DMath.AxisAngle(Vector3.UnitY, _angle % MathF.Tau);
    }

    public override void OnUpdate(float dt)
    {
        _sinceStep += dt;
        float angle = _before + (_angle - _before) * Math.Clamp(_sinceStep / Time.TickDelta, 0f, 1f);
        _seen.Rotation = Quaternion.CreateFromAxisAngle(Vector3.UnitY, angle % MathF.Tau);
    }
}
