using System;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>One tick of a player's controls. It is all the simulation knows of the keyboard and
/// the camera: a networked game sends this, and a replay stores it.</summary>
public struct PlayerInput
{
    /// <summary>Where to go in the world (x, z), at most 1 long.</summary>
    public Vector2 Move;
    public byte Jump, Dash;

    /// <summary>A level-up's pick: 1, 2 or 3 (0: none).</summary>
    public byte Choice;
}

/// <summary>
/// The player's bot in the simulation: it runs, hops and dashes over the arena on a
/// CharacterMover, one <see cref="Simulate"/> per tick. What it looks like is PlayerView's
/// business, and the camera's FollowCamera's: nothing here reads a frame's time or the screen.
/// </summary>
public sealed class Player : Component, IPredicted<PlayerInput>
{
    public const float RunSpeed = 7.5f, DashSpeed = 21f;
    public const int DashTicks = 10, DashCooldownTicks = 66;

    /// <summary>Ticks nothing hurts it after a hit, and between the points it mends.</summary>
    public const int HurtShield = 30, MendEvery = 120;

    [Sync] public int MendWait;
    [Sync] public int Health = 100;
    [Sync] public int MaxHealth = 100;

    /// <summary>Where the body faces: radians about +Y, 0 looking along -Z.</summary>
    [Sync] public float Yaw;

    /// <summary>Ticks left of the dash under way, and until the next may start.</summary>
    [Sync] public int Dashing, DashCooldown;
    [Sync] public Vector2 DashDirection;

    /// <summary>Ticks left in which nothing hurts it (just hit).</summary>
    [Sync] public int Shielded;

    /// <summary>Where it was a tick ago and is now (the view draws between the two).</summary>
    public Vector3 Before, Now;

    /// <summary>The tick it was last hurt in (the view flinches, the camera shakes).</summary>
    public ulong HurtTick;

    /// <summary>Upgrades scale it (1: RunSpeed).</summary>
    [Sync] public float SpeedScale = 1f;

    public CharacterMover? Mover;

    /// <summary>A pick made with the mouse on the game's screen (1..3): the next tick's input takes it.</summary>
    public static byte PickedOnScreen;

    public bool Alive => Health > 0;

    /// <summary>Flat speed, m/s.</summary>
    public float Speed => Mover == null ? 0f : new Vector2(Mover.Velocity.X, Mover.Velocity.Z).Length();

    // Reads the controls only (it runs on the player's own machine alone): WASD relative to where
    // the camera looks, Space, Left Shift.
    public void BuildInput(ref PlayerInput input)
    {
        if (Demo.On)
        {
            Demo.Pilot(this, ref input);
            return;
        }
        float right = (Input.IsDown(Key.D) ? 1f : 0f) - (Input.IsDown(Key.A) ? 1f : 0f);
        float ahead = (Input.IsDown(Key.W) ? 1f : 0f) - (Input.IsDown(Key.S) ? 1f : 0f);
        (float sin, float cos) = MathF.SinCos(FollowCamera.Yaw);
        var move = new Vector2(cos * right - sin * ahead, -sin * right - cos * ahead);
        float length = move.Length();
        input.Move = length > 1f ? move / length : move;
        input.Jump = Input.IsDown(Key.Space) ? (byte)1 : (byte)0;  // (held: it hops again as it lands)
        input.Dash = Input.Pressed(Key.LeftShift) ? (byte)1 : (byte)0;
        input.Choice = Input.Pressed(Key.D1) ? (byte)1 : Input.Pressed(Key.D2) ? (byte)2 : Input.Pressed(Key.D3) ? (byte)3 : PickedOnScreen;
        PickedOnScreen = 0;
    }

    /// <summary>Takes health off (not while it dashes, nor just after a hit). Whether it did.</summary>
    public bool Hurt(int amount)
    {
        if (!Alive || Dashing > 0 || Shielded > 0)
            return false;
        Health = Math.Max(Health - amount, 0);
        Shielded = HurtShield;
        HurtTick = Time.Tick;
        Feedback.Add(Cue.Hurt, Entity.Position);
        return true;
    }

    public override void OnStart() => Before = Now = Entity.Position;

    /// <summary>As at the start of a run, at a place.</summary>
    public void Reset(Vector3 at)
    {
        Health = MaxHealth = 100;
        Yaw = 0f;
        Dashing = DashCooldown = Shielded = MendWait = 0;
        SpeedScale = 1f;
        Entity.Position = at;
        Before = Now = at;
        Mover ??= GetComponent<CharacterMover>();
        if (Mover != null)
            Mover.Velocity = Vector3.Zero;
    }

    public void Simulate(in PlayerInput given)
    {
        Mover ??= GetComponent<CharacterMover>();
        if (Mover == null)
            return;
        if (Progress.Choosing)
        {
            // The world waits for the pick: nothing moves.
            if (given.Choice != 0)
                Progress.Choose(given.Choice - 1, this);
            Before = Now;
            return;
        }
        if (!Run.Playing)
        {
            Before = Now;  // (before the start, paused, after the end)
            return;
        }
        if (Shielded > 0)
            --Shielded;
        // It mends by itself, slowly: a point every two seconds.
        if (Alive && Health < MaxHealth && ++MendWait >= MendEvery)
        {
            MendWait = 0;
            ++Health;
        }
        Vector2 move = Alive ? given.Move : Vector2.Zero;
        float length = move.Length();
        if (length > 1f)
        {
            move /= length;
            length = 1f;
        }
        if (length > 0.1f)
            Yaw = DMath.Atan2(-move.X, -move.Y);

        if (DashCooldown > 0)
            --DashCooldown;
        if (given.Dash != 0 && Alive && Dashing == 0 && DashCooldown == 0)
        {
            Dashing = DashTicks;
            DashCooldown = DashCooldownTicks;
            Feedback.Add(Cue.Dash, Entity.Position);
            DMath.SinCos(Yaw, out float sin, out float cos);
            DashDirection = length > 0.1f ? move / length : new Vector2(-sin, -cos);
        }
        Vector2 wish = move * (RunSpeed * SpeedScale);
        if (Dashing > 0)
        {
            --Dashing;
            wish = DashDirection * DashSpeed;
        }
        Mover.Move(new Vector3(wish.X, 0f, wish.Y), given.Jump != 0 && Alive);

        // The cliffs hold the arena; this is for whoever finds a way up them.
        Vector3 at = Entity.Position;
        float out2 = at.X * at.X + at.Z * at.Z;
        float limit = Arena.Radius + 6f;
        if (out2 > limit * limit)
        {
            float back = limit / MathF.Sqrt(out2);  // (a square root: the same bits everywhere)
            Entity.Position = new Vector3(at.X * back, at.Y, at.Z * back);
        }
        Before = Now;
        Now = Entity.Position;
    }
}
