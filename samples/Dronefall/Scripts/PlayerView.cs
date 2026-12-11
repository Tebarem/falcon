using System;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// What the player's bot looks like. The models have no skeleton (Tools/models/bot.forma: rigid
/// parts, each about its own pivot), so this poses them every frame from the simulation's state:
/// the body turns to where it goes, leans into its speed and bobs on its hover ring, the thruster
/// pods swing back and their jets grow as it speeds up, and the head looks where the camera does.
/// Nothing here feeds back into the simulation.
/// </summary>
public sealed class PlayerView : Component
{
    private const string Model = "Assets/Prefabs/Bot.fprefab";
    private const float HoverHeight = 0.95f;  // the body's centre above the ground under it

    /// <summary>Where the bot is drawn this frame (its feet): what the camera follows.</summary>
    public Vector3 Shown { get; private set; }

    private Player? _player;
    private Entity _root, _body, _head, _podLeft, _podRight, _jetLeft, _jetRight;
    private float _yaw, _lean, _bank, _swing, _crouch;
    private Vector3 _podLeftAt, _podRightAt;

    public override void OnStart()
    {
        _player = GetComponent<Player>();
        _root = Prefab.Spawn(Model, Entity.Position, Quaternion.Identity);  // (a root: placed between ticks, below)
        if (!_root.IsValid)
        {
            Log.Warning($"PlayerView: no {Model}");
            return;
        }
        _body = Entity.Find("Body", _root);
        _head = Entity.Find("Head", _root);
        _podLeft = Entity.Find("Pod Left", _root);
        _podRight = Entity.Find("Pod Right", _root);
        if (!_body.IsValid || !_head.IsValid || !_podLeft.IsValid || !_podRight.IsValid)
        {
            Log.Warning($"PlayerView: {Model} has not the parts this poses (Body, Head, Pod Left, Pod Right)");
            _root.Destroy();
            _root = default;
            return;
        }
        _jetLeft = Entity.Find("Jet", _podLeft);
        _jetRight = Entity.Find("Jet", _podRight);
        _podLeftAt = _podLeft.LocalPosition;
        _podRightAt = _podRight.LocalPosition;
        _yaw = _player?.Yaw ?? 0f;
        Shown = Entity.Position;
    }

    public override void OnDestroy()
    {
        if (_root.IsValid && _root.IsAlive)
            _root.Destroy();
    }

    public override void OnUpdate(float dt)
    {
        if (_player == null || !_root.IsValid || !_root.IsAlive)
            return;
        CharacterMover? mover = _player.Mover;
        Vector3 velocity = mover?.Velocity ?? Vector3.Zero;
        float speed = new Vector2(velocity.X, velocity.Z).Length();
        float pace = Math.Clamp(speed / Player.RunSpeed, 0f, 2.5f);
        float ease = 1f - MathF.Exp(-12f * dt);

        // Turning: the short way round to where the simulation faces, banking into the turn.
        float turn = MathF.IEEERemainder(_player.Yaw - _yaw, MathF.Tau);
        _yaw += turn * (1f - MathF.Exp(-14f * dt));
        _bank += (Math.Clamp(-turn * 0.5f, -0.4f, 0.4f) * Math.Min(pace, 1f) - _bank) * ease;
        _lean += (Math.Min(pace, 1.6f) * 0.2f + (_player.Dashing > 0 ? 0.3f : 0f) - _lean) * ease;

        // Off the ground it tucks up; landing, it dips.
        bool air = mover != null && !mover.Grounded;
        _crouch += ((air ? -0.08f : 0f) - _crouch) * ease;
        float time = (float)Time.Total;
        float bob = MathF.Sin(time * 2.6f) * 0.045f * (air ? 0.2f : 1f);

        Shown = Vector3.Lerp(_player.Before, _player.Now, Blend.Alpha);
        _root.World = WorldTransform.From(
            Shown + new Vector3(0f, HoverHeight + bob + _crouch, 0f),
            Quaternion.CreateFromYawPitchRoll(_yaw, -_lean, _bank),
            Vector3.One);

        // The head: toward where the camera looks, as far as a neck goes, and level.
        float look = Math.Clamp(MathF.IEEERemainder(FollowCamera.Yaw - _yaw, MathF.Tau), -1.2f, 1.2f);
        _head.LocalRotation = Quaternion.CreateFromYawPitchRoll(look, _lean * 0.8f, -_bank);

        // The pods swing back with speed, and sway a little out of step with each other.
        _swing += (Math.Min(pace, 1.8f) * 0.55f - _swing) * ease;
        float sway = MathF.Sin(time * 3.1f) * 0.06f;
        _podLeft.LocalPosition = _podLeftAt + new Vector3(0f, sway * 0.3f, 0f);
        _podRight.LocalPosition = _podRightAt - new Vector3(0f, sway * 0.3f, 0f);
        _podLeft.LocalRotation = Quaternion.CreateFromYawPitchRoll(0f, _swing + sway, 0.12f + _bank * 0.5f);
        _podRight.LocalRotation = Quaternion.CreateFromYawPitchRoll(0f, _swing - sway, -0.12f + _bank * 0.5f);
        float jet = 0.7f + pace * 0.6f + MathF.Sin(time * 31f) * 0.08f + (_player.Dashing > 0 ? 1.2f : 0f);
        if (_jetLeft.IsValid && _jetRight.IsValid)
        {
            _jetLeft.LocalScale = new Vector3(1f, jet, 1f);
            _jetRight.LocalScale = new Vector3(1f, jet, 1f);
        }
    }
}
