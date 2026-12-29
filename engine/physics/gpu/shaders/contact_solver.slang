// Box3D's soft step contact solver on the GPU: contact_solver_wide.inl and the integration in
// solver.c, one constraint a thread. Each graph color is a dispatch (no two of its constraints share a
// moving body), and the overflow one goes through its constraints in order on a single thread. The
// constraints of the contacts the CPU found come first, then the GPU's own within regions (solve_regions.slang), then
// those between them, by color. Their bodies are those of solverStates, which are in the order of the regions.
#include "contact_constraints.slang"

[[vk::binding(13, 0)]] RWStructuredBuffer<uint> awakeBodies : register(u13);
[[vk::binding(19, 0)]] StructuredBuffer<CpuContact> cpuContacts : register(t3);
[[vk::binding(20, 0)]] StructuredBuffer<Manifold> cpuManifolds : register(t4);

[[vk::binding(14, 0)]] RWStructuredBuffer<CpuImpulse> cpuImpulses : register(u14);
[[vk::binding(15, 0)]] RWStructuredBuffer<Hit> hits : register(u15);
[[vk::binding(14, 0)]] RWStructuredBuffer<Motion> motions : register(u14);

// --- bodies ---

static const float WARM_UNIT = 1.0 / (1 << 16);

// The solver's copy of all bodies.
[shader("compute")]
[numthreads(64, 1, 1)]
void takeBodies(uint id : SV_DispatchThreadID)
{
    if (id >= push.count)
        return;
    State s = states[id];
    if ((masses[id].flags & BODY_FROZEN) != 0)
    {
        s.invMass = 0;
        s.i0 = s.i1 = s.i2 = 0;
    }
    solverStates[solverOf(id)] = s;
}

// (start is the substep. The contacts are warm started here, all at once. From the second on their impulses are what
// changed the body's velocities in the one before, whichever contacts those are.)
[shader("compute")]
[numthreads(64, 1, 1)]
void integrateVelocities(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    BodyProps p = bodyProps[id];
    Mass m = masses[id];
    if ((m.flags & BODY_FROZEN) != 0)
        return;
    float h = params.h;
    uint at = solverOf(id);

    float3 v = solverStates[at].v;
    float3 w = solverStates[at].w;
    float3 pushV, pushW;
    if (push.start > 0)
    {
        pushV = v - asfloat(unpushed[at].v);
        pushW = w - asfloat(unpushed[at].w);
    }
    else
    {
        pushV = WARM_UNIT * unpushed[at].v;
        pushW = WARM_UNIT * unpushed[at].w;
    }
    float gravityScale = p.invMass > 0 ? p.gravityScale : 0;
    v = h * p.invMass * p.force + h * gravityScale * params.gravity + v / (1 + h * p.linearDamping);
    w = h * mulSym(inertiaOf(m), p.torque) + w / (1 + h * p.angularDamping);

    if (m.flags & BODY_GYROSCOPIC)
    {
        // One Newton-Raphson step of I * (w2 - w1) + h * cross(w2, I * w2) = 0, in the body's space.
        float4 q = mulQuat(turnOf(solverStates[at]), bodies[id].q);
        float3 o = invRotate(q, w);
        Sym3 I = { p.ixx, p.ixy, p.ixz, p.iyy, p.iyz, p.izz };
        float3 Io = mulSym(I, o);
        float3 b = h * cross(o, Io);
        float3 c0 = float3(I.xx + h * (o.y * I.xz - o.z * I.xy), I.xy + h * (o.z * I.xx - o.x * I.xz - Io.z),
                           I.xz + h * (o.x * I.xy - o.y * I.xx + Io.y));
        float3 c1 = float3(I.xy + h * (o.y * I.yz - o.z * I.yy + Io.z), I.yy + h * (o.z * I.xy - o.x * I.yz),
                           I.yz + h * (o.x * I.yy - o.y * I.xy - Io.x));
        float3 c2 = float3(I.xz + h * (o.y * I.zz - o.z * I.yz - Io.y), I.yz + h * (o.z * I.xz - o.x * I.zz + Io.x),
                           I.zz + h * (o.x * I.yz - o.y * I.xz));
        float det = dot(c0, cross(c1, c2));
        float inv = abs(det) > TINY ? 1 / det : 0;
        o -= inv * float3(dot(b, cross(c1, c2)), dot(c0, cross(b, c2)), dot(c0, cross(c1, b)));
        w = rotate(q, o);
    }
    unpushed[at].v = asint(v);
    unpushed[at].w = asint(w);
    solverStates[at].v = v + pushV;
    solverStates[at].w = w + pushW;
}

[shader("compute")]
[numthreads(64, 1, 1)]
void integratePositions(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    uint id = awakeBodies[i];
    if (params.solveRegions != 0 && placeOf(id) != NO_REGION)
        return;  // (its region does it)
    uint at = solverOf(id);
    State s = solverStates[at];
    moveBody(id, at, s);
    solverStates[at] = s;
}

// --- constraints ---

// Static and kinematic bodies are shared by a color's constraints: never written.
void storeVelocities(Constraint c, State a, State b)
{
    if (c.info & CONSTRAINT_DYNAMIC_A)
    {
        solverStates[c.bodyA].v = a.v;
        solverStates[c.bodyA].w = a.w;
    }
    if (c.info & CONSTRAINT_DYNAMIC_B)
    {
        solverStates[c.bodyB].v = b.v;
        solverStates[c.bodyB].w = b.w;
    }
}

// What the impulses of the step before do to a body, by all its contacts at once: in whole numbers, for which there
// are atomic sums (and whose order doesn't matter). A chip under a slab is pushed by many thousands of m/s from above,
// and from below as much: each may be more than fits, and wraps around, as long as their sum does.
int3 toWarmUnits(float3 v)
{
    float3 n = round(v / WARM_UNIT);
    n -= 4294967296.0 * floor(n / 4294967296.0 + 0.5);  // (exact; +2^31 becomes the other end)
    return int3(clamp(n, -2147483648.0, 2147483520.0));
}
void addWarmStart(uint body, float3 v, float3 w)
{
    int3 dv = toWarmUnits(v), dw = toWarmUnits(w);
#ifdef FALCON_WGSL
    for (uint k = 0; k < 3; ++k)
    {
        InterlockedAdd(unpushedWords[8 * body + k], asuint(dv[k]));
        InterlockedAdd(unpushedWords[8 * body + 4 + k], asuint(dw[k]));
    }
#else
    InterlockedAdd(unpushed[body].v.x, dv.x);
    InterlockedAdd(unpushed[body].v.y, dv.y);
    InterlockedAdd(unpushed[body].v.z, dv.z);
    InterlockedAdd(unpushed[body].w.x, dw.x);
    InterlockedAdd(unpushed[body].w.y, dw.y);
    InterlockedAdd(unpushed[body].w.z, dw.z);
#endif
}

// What is the same for all manifolds of a contact.
struct ContactMix
{
    uint bodyA, bodyB;
    float friction, restitution, rollingResistance;
    float3 tangentVelocity;
};

// A manifold's constraint. (more: how many of the same contact come after it)
void prepareManifold(uint index, Manifold m, ContactMix c, uint more, Body a, Body b, bool recycled, ContactState cached)
{
    State stateA = solverStates[solverOf(c.bodyA)], stateB = solverStates[solverOf(c.bodyB)];
    float invMass = stateA.invMass + stateB.invMass;
    Sym3 iA = inertiaOf(stateA), iB = inertiaOf(stateB);
    uint packedNormal = packNormal(m.normal);
    float3 normal = unpackNormal(packedNormal);
    float3 t1 = perp(normal);
    float3 t2 = cross(t1, normal);
    float warm = params.warmStart;

    Constraint r = (Constraint)0;
    r.bodyA = solverOf(c.bodyA);
    r.bodyB = solverOf(c.bodyB);
    r.normal = packedNormal;
    r.info = m.pointCount | (((a.flags | b.flags) & BODY_STATIC) ? CONSTRAINT_STATIC : 0) |
             ((a.flags & BODY_DYNAMIC) ? CONSTRAINT_DYNAMIC_A : 0) |
             ((b.flags & BODY_DYNAMIC) ? CONSTRAINT_DYNAMIC_B : 0) | (c.restitution > 0 ? CONSTRAINT_BOUNCY : 0) |
             (stateB.invMass >= stateA.invMass ? CONSTRAINT_ANCHOR_B : 0) | (more << CONSTRAINT_MORE_SHIFT);
    FrictionConstraint f = (FrictionConstraint)0;
    f.materials = packHalves(float4(c.restitution, c.rollingResistance, 0, 0)).x;
    f.tangentVelocity = packHalves(float4(dot(c.tangentVelocity, t1), dot(c.tangentVelocity, t2), 0, 0)).x;
    Impulses s = (Impulses)0;
    s.twist = warm * m.twistImpulse;
    s.friction = warm * float2(dot(m.frictionImpulse, t1), dot(m.frictionImpulse, t2));
    if (c.rollingResistance > 0)
        s.rolling = warm * m.rollingImpulse;

    // When a body has a TOI event the contact is made rigid by putting it slightly into the speculative band.
    float slop = params.linearSlop;
    float separationFloor = ((a.flags | b.flags) & BODY_HAD_TOI) ? 0.01 * slop : -FLT_MAX;
    // A frozen body gives no way: what is pressed into several of them would be pushed from one to the other forever.
    float deepest = ((a.flags | b.flags) & BODY_FROZEN) != 0 ? -slop : -FLT_MAX;
    float4 dqA = 0, dqB = 0;
    if (recycled)
    {
        dqA = mulQuat(a.q, float4(-cached.cachedRotationA.xyz, cached.cachedRotationA.w));
        dqB = mulQuat(b.q, float4(-cached.cachedRotationB.xyz, cached.cachedRotationB.w));
    }
    float3 dc = b.center - a.center;
    float3 vA = stateA.v, wA = stateA.w, vB = stateB.v, wB = stateB.w;

    r.offset = packHalves(float4(clamp(m.offset, -65504, 65504), 0));
    bool onB = (r.info & CONSTRAINT_ANCHOR_B) != 0;
    float unit = massUnit(invMass);
    float totalWeight = 0;
    float3 center = 0, anchors[4] = { float3(0), float3(0), float3(0), float3(0) };
    float4 separations = 0, normalMass = 0, relativeVelocity = 0;
    for (uint i = 0; i < m.pointCount; ++i)
    {
        ManifoldPoint mp = m.points[i];
        float3 rA = mp.anchorA, rB = mp.anchorA + m.offset;
        // (recycled: the anchors stay, the separation follows the bodies, as in a substep)
        float separation = recycled ? mp.baseSeparation + dot(dc + (rotate(dqB, rB) - rotate(dqA, rA)), m.normal)
                                    : mp.separation;
        float weight = clamp(2 - separation / speculativeDistance(), 1e-10, 1);
        anchors[i] = onB ? rB : rA;
        center += weight * anchors[i];
        totalWeight += weight;
        separations[i] = max(deepest, separation > -2 * slop ? max(separation, separationFloor) : separation);
        s.normal[i] = warm * m.normalImpulse[i];
    }
    r.setAnchors(0, packPair(anchors[0], anchors[1]));
    r.setAnchors(1, packPair(anchors[2], anchors[3]));
    r.separation = packHalves(separations);

    // (all with the rounded anchors: those are what the solver has)
    Contacts u = unpackContacts(r, invMass);
    for (uint n = 0; n < m.pointCount; ++n)
    {
        float3 rA, rB;
        anchorsOf(r, u, n, rA, rB);
        float3 rnA = cross(rA, normal), rnB = cross(rB, normal);
        float k = invMass + dot(rnA, mulSym(iA, rnA)) + dot(rnB, mulSym(iB, rnB));
        normalMass[n] = invOr0(k) / unit;
        relativeVelocity[n] = dot(normal, vB + cross(wB, rB) - vA - cross(wA, rA));
        if (c.restitution > 0 && relativeVelocity[n] < -params.restitutionThreshold)
            counters[COUNTER_RESTITUTION] = 1;
    }
    r.normalMass = packHalves(min(normalMass, 65504));
    f.relativeVelocity = packHalves(relativeVelocity);

    f.center = packHalves(float4(clamp(invOr0(totalWeight) * center, -65504, 65504), c.friction));
    center = unpackHalves(f.center).xyz;
    float3 centerA = center + u.offsetA, centerB = center + u.offsetB;
    float3 rtA1 = cross(centerA, t1), rtA2 = cross(centerA, t2);
    float3 rtB1 = cross(centerB, t1), rtB2 = cross(centerB, t2);
    float3 iA2 = mulSym(iA, rtA2), iB2 = mulSym(iB, rtB2);
    float kxx = invMass + dot(rtA1, mulSym(iA, rtA1)) + dot(rtB1, mulSym(iB, rtB1));
    float kyy = invMass + dot(rtA2, iA2) + dot(rtB2, iB2);
    float kxy = dot(rtA1, iA2) + dot(rtB1, iB2);
    float det = kxx * kyy - kxy * kxy;
    float invDet = abs(det) > TINY && totalWeight > 0 ? 1 / det : 0;
    float4 frictionMass = float4(invDet * kyy, -invDet * kxy, invDet * kxx, invOr0(dot(normal, mulSym(addSym(iA, iB), normal))));
    f.mass = packHalves(clamp(frictionMass / unit, -65504, 65504));
    constraints[index] = r;
    frictionConstraints[index] = f;
    impulses[index] = s;

    float3 friction = s.friction.x * t1 + s.friction.y * t2, turn = s.twist * normal + s.rolling;
    float3 P = friction, momentA = cross(centerA, friction) + turn, momentB = cross(centerB, friction) + turn;
    for (uint j = 0; j < m.pointCount; ++j)
    {
        float3 rA, rB;
        anchorsOf(r, u, j, rA, rB);
        P += s.normal[j] * normal;
        momentA += s.normal[j] * cross(rA, normal);
        momentB += s.normal[j] * cross(rB, normal);
    }
    if (r.info & CONSTRAINT_DYNAMIC_A)
        addWarmStart(r.bodyA, -stateA.invMass * P, -mulSym(iA, momentA));
    if (r.info & CONSTRAINT_DYNAMIC_B)
        addWarmStart(r.bodyB, stateB.invMass * P, mulSym(iB, momentB));
}

// The contacts the GPU found, by color.
[shader("compute")]
[numthreads(64, 1, 1)]
void prepareContacts(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_SOLVED])
        return;
    uint id = colorContacts[i];
    Contact contact = contacts[id];
    ContactState state = contactStates[id];
    ContactMix mix = { contact.bodyA, contact.bodyB, contact.friction, contact.restitution, contact.rollingResistance, 0 };
    // (the cached rotations are those of when the manifold was made)
    if (any(contact.tangentVelocityA != 0) || any(contact.tangentVelocityB != 0))
        mix.tangentVelocity = rotate(state.cachedRotationA, contact.tangentVelocityA) -
                              rotate(state.cachedRotationB, contact.tangentVelocityB);
    prepareManifold(params.cpuManifoldCount + i, manifolds[id], mix, 0, bodies[contact.bodyA], bodies[contact.bodyB],
                    (state.flags & STATE_RECYCLED) != 0, state);
}

// The contacts the CPU found.
[shader("compute")]
[numthreads(64, 1, 1)]
void prepareCpuContacts(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    CpuContact contact = cpuContacts[i];
    Body a = bodies[contact.bodyA], b = bodies[contact.bodyB];
    ContactMix mix = { contact.bodyA, contact.bodyB, contact.friction, contact.restitution, contact.rollingResistance,
                       contact.tangentVelocity };
    for (uint k = 0; k < contact.manifoldCount; ++k)
        prepareManifold(contact.manifoldStart + k, cpuManifolds[contact.manifoldStart + k], mix,
                        contact.manifoldCount - 1 - k, a, b, false, (ContactState)0);
}

// (one of them, with its bodies in the buffers)
#define WITH_BODIES(solve)                                                                                             \
    Constraint c = constraints[first];                                                                                 \
    State a = solverStates[c.bodyA], b = solverStates[c.bodyB];                                                        \
    solve(first, c, a, b);                                                                                             \
    storeVelocities(c, a, b);
void pushConstraint(uint first)
{
    WITH_BODIES(pushBodies)
}
void restituteConstraint(uint first)
{
    if (counters[COUNTER_RESTITUTION] == 0 || !mayBounce(first))
        return;
    WITH_BODIES(restituteBodies)
}
void relaxConstraint(uint first)
{
    WITH_BODIES(relaxBodies)
}

// The constraints of a color (a) that the GPU found, or (b) of the CPU's contacts from start on: a contact's first.
bool findConstraint(uint i, out uint index)
{
    bool given = push.b != 0;
    if (i >= (given ? push.count : counters[COUNTER_BETWEEN_SIZE + push.a]))
        return false;
    index = given ? cpuContacts[push.start + i].manifoldStart
                  : params.cpuManifoldCount + counters[COUNTER_COLOR_START + push.a] + i;
    return true;
}
// Where a color is dispatched by the last step's count (gpuChecksArgs) this one may have more: push.count threads go
// round again then, which they may, the contacts of a color share no body.
#ifdef FALCON_PORTABLE
#define NEXT_ROUND(i) (push.b == 0 && push.count > 0 && (i += push.count) >= push.count)
#else
#define NEXT_ROUND(i) false
#endif
#define BY_COLOR(name, solve)                                                                                          \
    [shader("compute")]                                                                                                \
    [numthreads(64, 1, 1)]                                                                                             \
    void name(uint i : SV_DispatchThreadID)                                                                            \
    {                                                                                                                  \
        uint index;                                                                                                    \
        do                                                                                                             \
        {                                                                                                              \
            if (!findConstraint(i, index))                                                                             \
                break;                                                                                                 \
            solve(index);                                                                                              \
        } while (NEXT_ROUND(i));                                                                                       \
    }
BY_COLOR(pushContacts, pushConstraint)
BY_COLOR(relaxContacts, relaxConstraint)

[shader("compute")]
[numthreads(64, 1, 1)]
void restituteContacts(uint i : SV_DispatchThreadID)
{
    uint index;
    do
    {
        if (!findConstraint(i, index))
            break;
        restituteConstraint(index);
    } while (NEXT_ROUND(i));
}

// The overflow color, whose constraints do share bodies: the CPU's, then the GPU's.
#define IN_ORDER(name, solve)                                                                                          \
    [shader("compute")]                                                                                                \
    [numthreads(1, 1, 1)]                                                                                              \
    void name()                                                                                                        \
    {                                                                                                                  \
        for (uint i = 0; i < params.cpuOverflowCount; ++i)                                                             \
            solve(cpuContacts[params.cpuOverflowStart + i].manifoldStart);                                                                        \
        uint start = params.cpuManifoldCount + counters[COUNTER_COLOR_START + OVERFLOW_COLOR];                          \
        for (uint j = 0; j < counters[COUNTER_BETWEEN_SIZE + OVERFLOW_COLOR]; ++j)                                     \
            solve(start + j);                                                                                          \
    }
IN_ORDER(pushOverflow, pushConstraint)
IN_ORDER(relaxOverflow, relaxConstraint)
IN_ORDER(restituteOverflow, restituteConstraint)

// How fast a contact's surfaces pass each other, or a ball of it rolls.
void reportMotion(Contact c, Constraint constraint, float4 normalImpulse)
{
    uint count = constraint.info & CONSTRAINT_POINTS;
    Contacts u = unpackContacts(constraint, 0);
    float3 centerA = 0, centerB = 0, normal = u.normal;
    float impulse = 0;
    for (uint k = 0; k < count; ++k)
    {
        float3 rA, rB;
        anchorsOf(constraint, u, k, rA, rB);
        centerA += rA / count;
        centerB += rB / count;
        impulse += normalImpulse[k];
    }
    State a = solverStates[solverOf(c.bodyA)], b = solverStates[solverOf(c.bodyB)];
    float3 slip = a.v + cross(a.w, centerA) - b.v - cross(b.w, centerB);
    slip -= dot(slip, normal) * normal;
    float speed = length(slip);
    float fastest = speed;
    if (shapes[c.shapeA].type == SHAPE_SPHERE)
        fastest = max(fastest, shapes[c.shapeA].radius * length(a.w));
    if (shapes[c.shapeB].type == SHAPE_SPHERE)
        fastest = max(fastest, shapes[c.shapeB].radius * length(b.w));
    if (fastest <= params.motionSpeed || impulse <= 0)
        return;
    uint slot;
    InterlockedAdd(counters[COUNTER_MOTIONS], 1, slot);
    if (slot >= MOST_MOTIONS)
        return;
    Motion m = (Motion)0;
    m.shapeA = c.shapeA;
    m.shapeB = c.shapeB;
    m.slip = speed;
    m.impulse = impulse;
    m.position = bodies[c.bodyA].center + a.dp + centerA;
    m.normal = normal;
    motions[slot] = m;
}

// Impulses back into the manifolds (the next step's warm start), and what the CPU wants to know of.
[shader("compute")]
[numthreads(64, 1, 1)]
void storeImpulses(uint i : SV_DispatchThreadID)
{
    if (i >= counters[COUNTER_SOLVED])
        return;
    uint id = colorContacts[i], mi = params.cpuManifoldCount + i;
    Constraint constraint = constraints[mi];
    Impulses s = impulses[mi];
    float3 normal = unpackNormal(constraint.normal);
    float3 t1 = perp(normal);
    manifolds[id].frictionImpulse = s.friction.x * t1 + s.friction.y * cross(t1, normal);
    manifolds[id].twistImpulse = s.twist;
    manifolds[id].rollingImpulse = s.rolling;
    uint count = constraint.info & CONSTRAINT_POINTS;
    Contact c = contacts[id];
    bool hitEvents = (c.flags & CONTACT_HIT_EVENTS) != 0;
    float4 relativeVelocity = hitEvents ? unpackHalves(frictionConstraints[mi].relativeVelocity) : 0;
    float speed = params.hitThreshold;
    uint hit = ~0u;
    for (uint k = 0; k < count; ++k)
    {
        if (-relativeVelocity[k] > speed && s.totalNormal[k] > 0)
        {
            speed = -relativeVelocity[k];
            hit = k;
        }
    }
    manifolds[id].normalImpulse = s.normal;
    manifolds[id].totalNormalImpulse = s.totalNormal;
    manifolds[id].normalVelocity = relativeVelocity;
    if (!hitEvents)
        return;
    if (hit != ~0u)
    {
        uint slot;
        InterlockedAdd(counters[COUNTER_HITS], 1, slot);
        if (slot < MOST_HITS)
        {
            float3 rA, rB;
            anchorsOf(constraint, unpackContacts(constraint, 0), hit, rA, rB);
            Hit h = (Hit)0;
            h.shapeA = c.shapeA;
            h.shapeB = c.shapeB;
            h.speed = speed;
            h.bodyA = c.bodyA;
            h.bodyB = c.bodyB;
            // (the bodies haven't moved yet: finishBodies does that)
            h.point = 0.5 * (bodies[c.bodyA].center + solverStates[solverOf(c.bodyA)].dp + rA + bodies[c.bodyB].center +
                             solverStates[solverOf(c.bodyB)].dp + rB);
            h.normal = normal;
            hits[slot] = h;
        }
    }
    reportMotion(c, constraint, s.normal);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void storeCpuImpulses(uint i : SV_DispatchThreadID)
{
    if (i >= push.count)
        return;
    float3 normal = unpackNormal(constraints[i].normal);
    float3 t1 = perp(normal);
    Impulses s = impulses[i];
    CpuImpulse r = (CpuImpulse)0;
    r.friction = s.friction.x * t1 + s.friction.y * cross(t1, normal);
    r.twist = s.twist;
    r.rolling = s.rolling;
    r.normal = s.normal;
    r.totalNormal = s.totalNormal;
    r.normalVelocity = unpackHalves(frictionConstraints[i].relativeVelocity);
    cpuImpulses[i] = r;
}
