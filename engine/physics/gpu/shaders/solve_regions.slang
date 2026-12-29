// The contacts between the bodies of a region, by one group of threads: it takes the bodies into its own memory,
// goes through the region's constraints there color by color, and puts the bodies back. (Memory traffic is what
// limits the solver. With each color a dispatch over the whole world every body is fetched and stored for each of
// its contacts, twice a substep.) Contacts between regions are solved before and after, as contact_solver.slang does.
#include "contact_constraints.slang"

groupshared State regionBodies[REGION_SIZE];
groupshared uint starts[COLOR_COUNT + 1];

static const uint THREADS = 64;

// (WGSL has a barrier only where all threads of the group are sure to come, so what decides that has to be the same for
// all by its rules, too: this load makes it so)
#ifdef FALCON_WGSL
#define START_OF(color) fxUniformLoad(starts[color])
#else
#define START_OF(color) starts[color]
#endif

uint bodyAt(uint place)
{
    return bodyColors[4 * params.bodyStride + place];
}

void loadRegion(uint region, uint thread)
{
    for (uint k = thread; k < REGION_SIZE; k += THREADS)
    {
        regionBodies[k] = solverStates[region * REGION_SIZE + k];
    }
    if (thread <= COLOR_COUNT)
        starts[thread] = params.cpuManifoldCount + stretchStart(stretchWithin(region, thread));
}

// (a body that isn't dynamic is not of the region, and not written)
State bodyOf(uint body, bool isDynamic)
{
    if (isDynamic)
        return regionBodies[body % REGION_SIZE];
    return solverStates[body];
}
void storeBodies(Constraint c, State a, State b)
{
    if (c.info & CONSTRAINT_DYNAMIC_A)
    {
        regionBodies[c.bodyA % REGION_SIZE].v = a.v;
        regionBodies[c.bodyA % REGION_SIZE].w = a.w;
    }
    if (c.info & CONSTRAINT_DYNAMIC_B)
    {
        regionBodies[c.bodyB % REGION_SIZE].v = b.v;
        regionBodies[c.bodyB % REGION_SIZE].w = b.w;
    }
}

// (solve: a statement for the constraint at `index`, c, and its bodies a and b)
#define FOR_REGION(wanted, solve)                                                                                              \
    for (uint color = 0; color < params.regionColorLimit; ++color)                                                     \
    {                                                                                                                  \
        uint begin = START_OF(color), end = START_OF(color + 1);                                                       \
        if (begin == end)                                                                                              \
            continue;                                                                                                  \
        for (uint index = begin + thread; index < end; index += THREADS)                                               \
        {                                                                                                              \
            if (!(wanted))                                                                                             \
                continue;                                                                                              \
            Constraint c = constraints[index];                                                                         \
            State a = bodyOf(c.bodyA, (c.info & CONSTRAINT_DYNAMIC_A) != 0);                                           \
            State b = bodyOf(c.bodyB, (c.info & CONSTRAINT_DYNAMIC_B) != 0);                                           \
            solve;                                                                                                     \
            storeBodies(c, a, b);                                                                                      \
        }                                                                                                              \
        GroupMemoryBarrierWithGroupSync();                                                                             \
    }

// A substep's push, its bodies' way, and its relaxing.
[shader("compute")]
[numthreads(THREADS, 1, 1)]
void solveRegions(uint region : SV_GroupID, uint thread : SV_GroupIndex)
{
    loadRegion(region, thread);
    GroupMemoryBarrierWithGroupSync();
    FOR_REGION(true, pushBodies(index, c, a, b))
    for (uint k = thread; k < REGION_SIZE; k += THREADS)
    {
        uint at = region * REGION_SIZE + k, id = bodyAt(at);
        if (id == NO_REGION)
            continue;
        State s = regionBodies[k];
        moveBody(id, at, s);
        regionBodies[k] = s;
    }
    GroupMemoryBarrierWithGroupSync();
    FOR_REGION(true, relaxBodies(index, c, a, b))
    for (uint j = thread; j < REGION_SIZE; j += THREADS)
        solverStates[region * REGION_SIZE + j] = regionBodies[j];
}

[shader("compute")]
[numthreads(THREADS, 1, 1)]
void restituteRegions(uint region : SV_GroupID, uint thread : SV_GroupIndex)
{
    if (counters[COUNTER_RESTITUTION] == 0)
        return;
    loadRegion(region, thread);
    GroupMemoryBarrierWithGroupSync();
    FOR_REGION(mayBounce(index), restituteBodies(index, c, a, b))
    for (uint k = thread; k < REGION_SIZE; k += THREADS)
    {
        solverStates[region * REGION_SIZE + k].v = regionBodies[k].v;
        solverStates[region * REGION_SIZE + k].w = regionBodies[k].w;
    }
}
