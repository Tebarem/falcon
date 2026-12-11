using System.Collections.Generic;
using System.Numerics;
using Falcon;

namespace Dronefall;

/// <summary>
/// Copies of one prefab, reused: a drone, a bolt or a shard that goes away is disabled and kept
/// for the next one, in place of deleting it and making another (hundreds a second in a fight).
/// The prefab's "pool" says how many can be alive at once; past it <see cref="Take"/> gives an
/// invalid entity, and that one thing is not drawn.
/// </summary>
public sealed class EntityPool
{
    private readonly string _prefab;
    private readonly Stack<Entity> _spare = new();

    public EntityPool(string prefab) => _prefab = prefab;

    public Entity Take(Vector3 at)
    {
        while (_spare.TryPop(out Entity e))
            if (e.IsAlive)
            {
                e.Enabled = true;
                return e;
            }
        return Prefab.Spawn(_prefab, at, Quaternion.Identity);
    }

    public void Return(Entity e)
    {
        if (!e.IsValid || !e.IsAlive)
            return;
        e.Enabled = false;
        _spare.Push(e);
    }

    /// <summary>The game stopped: the engine deleted its entities.</summary>
    public void Forget() => _spare.Clear();
}
