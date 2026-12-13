using System;
using System.Collections.Generic;
using System.Numerics;

namespace Falcon;

/// <summary>A wheel of a <see cref="Vehicle"/>: where it hangs and what it does, and how it is now.</summary>
public struct VehicleWheel
{
    /// <summary>Where its suspension is fixed (the vehicle's space): the wheel's middle when the
    /// spring is pressed all the way in.</summary>
    public Vector3 Mount;
    public float Radius;
    /// <summary>It turns with <see cref="Vehicle.Steer"/>; the motor drives it; the hand brake holds it.</summary>
    public bool Steers, Driven, HandBrake;

    /// <summary>It touches the ground (this step).</summary>
    public bool Grounded;
    /// <summary>How far its spring is pressed in (0: hanging, 1: all the way).</summary>
    public float Compression;
    /// <summary>How far it hangs below its mount now (m), its turn (radians, about the vehicle's up)
    /// and how far it has rolled (radians, about its axle).</summary>
    public float Drop, SteerAngle, Spin;
    /// <summary>Where it touches the ground and the ground's normal (world), and what it is on.</summary>
    public Vector3 Contact, Normal;
    public Entity Ground;
    /// <summary>How hard the ground pushes it (N) and how much it slides sideways (m/s).</summary>
    public float Load, Slip;
}

/// <summary>
/// A wheeled vehicle on its entity's dynamic body (a PhysicsBody with a collider): each wheel is a ray
/// down from its mount, held up by a sprung, damped suspension, gripping the ground with tyres that
/// drive, brake and turn. Scripts set <see cref="Throttle"/>, <see cref="Steer"/>, <see cref="Brake"/>
/// and <see cref="HandBrake"/>; the wheels' state (<see cref="Wheels"/>, <see cref="WheelPose"/>) turns
/// their meshes. Runs in OnFixedUpdate, before the physics step, so it is the same every run for the
/// same input. The vehicle's forward is its -Z, its right +X.
/// </summary>
public sealed class Vehicle : Component
{
    /// <summary>The body's mass (kg), set at the start.</summary>
    public float Mass = 1500f;
    /// <summary>Where the body's centre of mass is (the vehicle's space; its collider's middle).</summary>
    public Vector3 CenterOfMass;
    /// <summary>Suspension travel (m), its spring (hertz: how fast it bounces under the vehicle's
    /// weight) and damping ratio (1: no bounce).</summary>
    public float Travel = 0.35f, Spring = 1.6f, Damping = 0.6f;
    /// <summary>The motor's push (N, all driven wheels together), its top speed (m/s) and the
    /// reverse's (m/s).</summary>
    public float MotorForce = 9000f, TopSpeed = 25f, ReverseSpeed = 8f;
    /// <summary>The brakes' force (N, all wheels together) and the hand brake's.</summary>
    public float BrakeForce = 16000f, HandBrakeForce = 12000f;
    /// <summary>The steered wheels' most turn (radians), at a stop; it narrows with speed to
    /// <see cref="SteerAtSpeed"/> of it at the top speed.</summary>
    public float MaxSteer = 0.6f, SteerAtSpeed = 0.35f;
    /// <summary>Tyre grip: the most a tyre pushes for each newton it is pressed down with.</summary>
    public float Grip = 1.1f;
    /// <summary>Tyre forces act this much nearer the centre of mass's height (0: at the ground;
    /// 1: at its height, which never rolls it over).</summary>
    public float AntiRoll = 0.6f;
    /// <summary>Rolling resistance (N per m/s, all wheels).</summary>
    public float Rolling = 60f;

    /// <summary>Inputs: forward (1) or back (-1); left (-1) or right (1); the brake (0..1); the hand brake.</summary>
    public float Throttle, Steer, Brake;
    public bool HandBrake;

    private VehicleWheel[] _wheels = new VehicleWheel[4];
    private int _count;
    private bool _massSet;

    /// <summary>The wheels, as they are after the last step.</summary>
    public ReadOnlySpan<VehicleWheel> Wheels => _wheels.AsSpan(0, _count);

    /// <summary>Its speed along its forward (m/s; negative backing up), its speed over the ground,
    /// and whether any wheel touches the ground.</summary>
    public float ForwardSpeed { get; private set; }
    public float Speed { get; private set; }
    public bool Grounded { get; private set; }

    /// <summary>Adds a wheel; its index.</summary>
    public int AddWheel(Vector3 mount, float radius, bool steers, bool driven, bool handBrake = false)
    {
        if (_count == _wheels.Length)
            Array.Resize(ref _wheels, _count * 2);
        _wheels[_count] = new VehicleWheel { Mount = mount, Radius = radius, Steers = steers, Driven = driven, HandBrake = handBrake, Drop = Travel };
        return _count++;
    }

    public void ClearWheels() => _count = 0;

    /// <summary>Four wheels: the front pair steering, the driven pair (front, back or both) by
    /// <paramref name="drive"/> (1 front, 2 back, 3 all); mounts at ±halfTrack, front at -length/2.</summary>
    public void AddFourWheels(float halfTrack, float wheelBase, float height, float radius, int drive = 2)
    {
        ClearWheels();
        float f = -wheelBase * 0.5f, b = wheelBase * 0.5f;
        AddWheel(new Vector3(-halfTrack, height, f), radius, true, (drive & 1) != 0);
        AddWheel(new Vector3(halfTrack, height, f), radius, true, (drive & 1) != 0);
        AddWheel(new Vector3(-halfTrack, height, b), radius, false, (drive & 2) != 0, true);
        AddWheel(new Vector3(halfTrack, height, b), radius, false, (drive & 2) != 0, true);
    }

    /// <summary>A wheel's transform in the vehicle's space (its middle, turned by its steering and
    /// rolled about its axle, X): give it to the wheel mesh's local transform.</summary>
    public Matrix4x4 WheelPose(int wheel)
    {
        ref readonly VehicleWheel w = ref _wheels[wheel];
        return Matrix4x4.CreateRotationX(-w.Spin) * Matrix4x4.CreateRotationY(-w.SteerAngle) *
               Matrix4x4.CreateTranslation(w.Mount - Vector3.UnitY * w.Drop);
    }

    public override void OnStart() => _massSet = false;

    public override void OnFixedUpdate(float dt)
    {
        if (_count == 0 || dt <= 0f || !Physics.Body(Entity, out BodyInfo body) || body.Type != BodyType.Dynamic)
            return;
        if (!_massSet)
        {
            _massSet = Physics.SetMass(Entity, Mass);
            Physics.SetDamping(Entity, 0.05f, 0.4f);
        }
        Quaternion turn = Entity.Rotation;
        Vector3 origin = Entity.Position;
        Vector3 up = Vector3.Transform(Vector3.UnitY, turn), ahead = Vector3.Transform(-Vector3.UnitZ, turn);
        Vector3 com = origin + Vector3.Transform(CenterOfMass, turn);
        Vector3 v = body.Velocity, spin = body.AngularVelocity;
        ForwardSpeed = Vector3.Dot(v, ahead);
        Speed = v.Length();

        float perWheel = Mass / _count;
        float omega = 2f * MathF.PI * Spring;
        float k = perWheel * omega * omega, c = 2f * Damping * perWheel * omega;
        int driven = 0;
        for (int i = 0; i < _count; ++i)
            driven += _wheels[i].Driven ? 1 : 0;
        float speedShare = Math.Clamp(MathF.Abs(ForwardSpeed) / MathF.Max(TopSpeed, 0.1f), 0f, 1f);
        float steerAngle = Math.Clamp(Steer, -1f, 1f) * MaxSteer * (1f - (1f - SteerAtSpeed) * speedShare);
        float throttle = Math.Clamp(Throttle, -1f, 1f), brake = Math.Clamp(Brake, 0f, 1f);
        // (throttle against the way it rolls brakes it first)
        if (throttle * ForwardSpeed < 0f && MathF.Abs(ForwardSpeed) > 0.5f)
        {
            brake = MathF.Max(brake, MathF.Abs(throttle));
            throttle = 0f;
        }
        float top = throttle >= 0f ? TopSpeed : ReverseSpeed;
        float motor = throttle * MotorForce * Math.Clamp(1f - MathF.Abs(ForwardSpeed) / MathF.Max(top, 0.1f), 0f, 1f);

        QueryFilter filter = QueryFilter.All.Ignoring(Entity);
        bool anyGround = false;
        for (int i = 0; i < _count; ++i)
        {
            ref VehicleWheel w = ref _wheels[i];
            w.SteerAngle = w.Steers ? steerAngle : 0f;
            Vector3 mount = origin + Vector3.Transform(w.Mount, turn);
            float reach = Travel + w.Radius;
            w.Grounded = Physics.Raycast(mount, -up, out SurfaceHit hit, reach, filter);
            if (!w.Grounded)
            {
                w.Drop = Travel;
                w.Compression = 0f;
                w.Load = w.Slip = 0f;
                w.Ground = default;
                if (w.Driven)
                    w.Spin += throttle * 10f * dt;
                continue;
            }
            anyGround = true;
            float drop = MathF.Max(hit.Distance - w.Radius, 0f);
            float pressed = Travel - drop;
            Vector3 at = hit.Point;
            Vector3 pointV = v + Vector3.Cross(spin, at - com);
            float closing = -Vector3.Dot(pointV, up);
            float load = MathF.Max(k * pressed + c * closing, 0f);
            w.Drop = drop;
            w.Compression = Math.Clamp(pressed / MathF.Max(Travel, 1e-3f), 0f, 1f);
            w.Contact = at;
            w.Normal = hit.Normal;
            w.Ground = hit.Entity;
            w.Load = load;

            // The tyre: its forward along the ground, its side.
            (float s, float co) = MathF.SinCos(w.SteerAngle);
            Vector3 right = Vector3.Transform(Vector3.UnitX, turn);
            Vector3 wheelAhead = ahead * co + right * s;
            Vector3 n = hit.Normal;
            Vector3 fwd = wheelAhead - n * Vector3.Dot(wheelAhead, n);
            fwd = fwd.LengthSquared() > 1e-8f ? Vector3.Normalize(fwd) : ahead;
            Vector3 side = Vector3.Cross(fwd, n);
            float along = Vector3.Dot(pointV, fwd), across = Vector3.Dot(pointV, side);
            w.Slip = across;

            // Sideways: take away the slide (as much as grip allows); along: motor, brakes, rolling.
            float lateral = -across * perWheel / dt * 0.5f;
            float longitudinal = w.Driven && driven > 0 ? motor / driven : 0f;
            float stop = brake * BrakeForce / _count + (HandBrake && w.HandBrake ? HandBrakeForce / 2f : 0f);
            if (stop > 0f)
                longitudinal -= MathF.Sign(along) * MathF.Min(stop, MathF.Abs(along) * perWheel / dt);
            longitudinal -= along * Rolling / _count;
            if (MathF.Abs(throttle) < 0.01f && MathF.Abs(along) < 0.3f)
                longitudinal -= along * perWheel / dt * 0.5f;  // (parked: it doesn't creep down a slope)
            float most = Grip * load;
            Vector2 tyre = new(longitudinal, lateral);
            float size = tyre.Length();
            if (size > most && size > 0f)
                tyre *= most / size;
            Vector3 lever = at + up * (Vector3.Dot(com - at, up) * AntiRoll);
            Physics.AddForce(Entity, up * load, at);
            Physics.AddForce(Entity, fwd * tyre.X + side * tyre.Y, lever);
            w.Spin += along / MathF.Max(w.Radius, 0.05f) * dt;
            if (w.Spin > MathF.Tau || w.Spin < -MathF.Tau)
                w.Spin %= MathF.Tau;
        }
        Grounded = anyGround;
        if (MathF.Abs(throttle) > 0.01f || MathF.Abs(Steer) > 0.01f)
            Physics.SetAwake(Entity, true);
    }
}
