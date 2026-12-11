using System;
using System.Numerics;
using System.Runtime.CompilerServices;
using Falcon;

namespace Dronefall;

/// <summary>
/// The game. Play in the editor starts it (OnStart), calls OnUpdate every frame, and Stop ends it
/// (OnStop) and puts the scene back: entities and components the game made are removed, and
/// what it moved returns to where it was.
/// Keep the game's state in ECS components (see Falcon.Ecs and Query): they survive a rebuild
/// while playing, fields don't.
/// </summary>
public sealed class DronefallGame : Game
{
    [ModuleInitializer]
    internal static void Register() => Register<DronefallGame>();

    /// <summary>The player's entity (invalid before the game starts).</summary>
    public static Entity PlayerEntity { get; private set; }

    public static Player? Player { get; private set; }

    public static PlayerView? View { get; private set; }

    public override void OnStart()
    {
        Demo.Start();
        Begin();
    }

    // The arena read and the player made, once the ground is there to stand on. Run by itself,
    // the game starts a few frames before the terrain's tiles are in, and their collision comes
    // a few frames after their heights (a player made in between falls through the world):
    // OnUpdate asks again until a ray down finds the ground.
    private static void Begin()
    {
        if (Player != null || !Arena.Build())
            return;
        if (!Physics.Raycast(new Vector3(0f, Arena.Height(0f, 0f) + 30f, 0f), -Vector3.UnitY, out _, 60f))
            return;  // (its heights are in, its collision is not yet)
        Player = MakePlayer(Arena.OnGround(0f, 0f, 0.2f));
        PlayerEntity = Player.Entity;
        View = PlayerEntity.GetComponent<PlayerView>();
        Log.Info($"Dronefall: started ({Arena.Obstacles.Count} obstacles)");
    }

    // The scene holds the arena only: the player is made here, of code and one prefab.
    private static Player MakePlayer(Vector3 at)
    {
        Entity e = Ecs.Create();
        e.Name = "Player";
        Ecs.Set(e, WorldTransform.From(at, Quaternion.Identity, Vector3.One));
        CharacterMover mover = e.AddComponent<CharacterMover>();
        mover.Radius = 0.4f;
        mover.Height = 1.5f;
        mover.JumpSpeed = 8f;
        mover.Acceleration = 70f;
        mover.AirControl = 0.6f;
        Player player = e.AddComponent<Player>();
        e.AddComponent<PlayerView>();
        return player;
    }

    public override void OnUpdate(float dt)
    {
        Begin();
        // For trying things out: F6 fills the arena with drones, F7 gives every weapon, F8 calls
        // the Carrier, F9 lets the game play itself.
        if (Input.Pressed(Key.F9))
            Demo.On = !Demo.On;
        Demo.Update();
        if (Input.Pressed(Key.F6))
            Director.Fill = !Director.Fill;
        if (Input.Pressed(Key.F8))
            Director.CarrierCalled = true;
        if (Input.Pressed(Key.F7))
            for (Upgrade u = Upgrade.Bolt; u <= Upgrade.Pulse; ++u)
                Progress.Levels[(int)u] = Math.Max(Progress.Of(u), 3);
        PerformanceHud.Update(dt);  // frame time, fps, CPU, RAM and GPU over the view (F3 hides it)
    }

    public override void OnStop()
    {
        Demo.On = false;
        Time.Scale = 1f;
        Player = null;
        View = null;
        PlayerEntity = default;
        Log.Info("Dronefall: stopped");
    }
}
