// (In its own folder: beside engine/physics/physics_world.h, Box3D's of the same name would not be found.)
#include "moving_contacts.h"

#include "body.h"
#include "constraint_graph.h"
#include "contact.h"
#include "gpu_hooks.h"
#include "physics_world.h"
#include "shape.h"
#include "solver_set.h"

int fxContactSlots( b3WorldId worldId )
{
    return b3GetWorldFromId( worldId )->contacts.count;
}

// The body's velocity, and how fast its surface can pass its centre.
static b3Vec3 surfaceSpeed( const b3World* world, int bodyId, float* turn )
{
    const b3Body* body = world->bodies.data + bodyId;
    if ( body->setIndex != b3_awakeSet )
    {
        *turn = 0.0f;
        return b3Vec3_zero;
    }
    B3_GPU_SYNC_BODY( (b3World*)world, bodyId );
    const b3SolverSet* awake = b3GetFixedSolverSet( (b3World*)world, b3_awakeSet );
    const b3BodyState* state = awake->bodyStates.data + body->localIndex;
    *turn = b3Length( state->angularVelocity ) * b3Length( awake->bodySims.data[body->localIndex].maxExtent );
    return state->linearVelocity;
}

int fxMovingContacts( b3WorldId worldId, float minSpeed, int begin, int end, fxMovingContact* contacts )
{
    const b3World* world = b3GetWorldFromId( worldId );
    int count = 0;
    for ( int i = begin; i < end; ++i )
    {
        const b3Contact* contact = world->contacts.data + i;
        const uint32_t needed = b3_contactTouchingFlag | b3_simEnableHitEvent;
        if ( contact->contactId != i || contact->setIndex != b3_awakeSet || ( contact->flags & needed ) != needed )
        {
            continue;
        }
        float turnA, turnB;
        b3Vec3 vA = surfaceSpeed( world, contact->edges[0].bodyId, &turnA );
        b3Vec3 vB = surfaceSpeed( world, contact->edges[1].bodyId, &turnB );
        float speed = b3Length( b3Sub( vA, vB ) ) + turnA + turnB;
        if ( speed > minSpeed )
        {
            contacts[count++] = ( fxMovingContact ){
                .id = { i + 1, worldId.index1 - 1, 0, contact->generation },
                .speed = speed,
            };
        }
    }
    return count;
}

int fxAwakeContacts( b3WorldId worldId )
{
    b3World* world = b3GetWorldFromId( worldId );
    int count = b3GetSolverSet( world, b3_awakeSet )->contactIndices.count;
    for ( int i = 0; i < B3_GRAPH_COLOR_COUNT; ++i )
    {
        const b3GraphColor* color = world->constraintGraph.colors + i;
        count += color->convexContacts.count + color->contacts.count;
    }
    return count;
}
