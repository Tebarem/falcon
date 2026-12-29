// Box3D's soft step contact constraints, each on its two bodies as whoever solves it has them at hand: in the
// buffers (contact_solver.slang), or in a group's own memory (solve_regions.slang).
#include "physics_types.slang"

float invOr0(float x)
{
    return x > 0 ? 1 / x : 0;
}

// A constraint as it is worked with. The separations are those at the start of the step.
struct Contacts
{
    float3 normal;
    float3 offsetA, offsetB;  // from the anchors it has to those on A and on B
    float4 separation, normalMass;
};
// What masses are in units of. (a pair without any has inertia alone: as it is)
float massUnit(float invMass)
{
    return invMass > 0 ? 1 / invMass : 1;
}
Contacts unpackContacts(Constraint c, float invMass)
{
    Contacts u;
    u.normal = unpackNormal(c.normal);
    float3 offset = unpackHalves(c.offset).xyz;
    bool onB = (c.info & CONSTRAINT_ANCHOR_B) != 0;
    u.offsetA = onB ? -offset : 0;
    u.offsetB = onB ? 0 : offset;
    u.separation = unpackHalves(c.separation);
    u.normalMass = massUnit(invMass) * unpackHalves(c.normalMass);
    return u;
}
void anchorsOf(Constraint c, Contacts u, uint i, out float3 rA, out float3 rB)
{
    float3 even, odd;
    unpackPair(c.anchors(i >> 1), even, odd);
    float3 anchor = (i & 1) != 0 ? odd : even;
    rA = anchor + u.offsetA;
    rB = anchor + u.offsetB;
}

// Where a body gets in a substep. (a speed limit it hit is noted down, and that contacts had no part in it)
void moveBody(uint id, uint at, inout State s)
{
    bool capped = false;
    float3 v = s.v, w = s.w;
    float vv = dot(s.v, s.v);
    if (vv > params.maxLinearSpeed * params.maxLinearSpeed)
    {
        s.v *= params.maxLinearSpeed / sqrt(vv);
        capped = true;
    }
    float ww = dot(s.w, s.w);
    if (ww > params.maxAngularSpeed * params.maxAngularSpeed && (masses[id].flags & BODY_FAST_ROTATION) == 0)
    {
        s.w *= params.maxAngularSpeed / sqrt(ww);
        capped = true;
    }
    if (capped)
    {
        masses[id].flags |= BODY_SPEED_CAPPED;
        unpushed[at].v = asint(asfloat(unpushed[at].v) + s.v - v);
        unpushed[at].w = asint(asfloat(unpushed[at].w) + s.w - w);
    }
    s.dp += params.h * s.v;
    float4 dq = turnOf(s);
    dq = normalizeQuat(dq + mulQuat(float4(0.5 * params.h * s.w, 0), dq));
    s.dq = dq.w < 0 ? -dq.xyz : dq.xyz;
}

// The non-penetration constraints with the soft bias: no friction, no restitution.
void pushBodies(uint first, Constraint c, inout State a, inout State b)
{
    Sym3 iA = inertiaOf(a), iB = inertiaOf(b);
    float4 dqA = turnOf(a), dqB = turnOf(b);
    bool isStatic = (c.info & CONSTRAINT_STATIC) != 0;
    float biasRate = isStatic ? params.staticBias : params.dynamicBias;
    float massScale = isStatic ? params.staticMass : params.dynamicMass;
    float impulseScale = isStatic ? params.staticImpulse : params.dynamicImpulse;
    float3 dp = b.dp - a.dp;
    float invMass = a.invMass + b.invMass;

    for (uint mi = first;; c = constraints[++mi])
    {
        Contacts u = unpackContacts(c, invMass);
        float3 normal = u.normal;
        float4 held = impulses[mi].normal;
        float normalSeparation = dot(normal, dp);
        // (how the normal turns as seen from the bodies)
        float3 turnedA = invRotate(dqA, normal) - normal, turnedB = invRotate(dqB, normal) - normal;
        float linearVelocity = dot(normal, b.v - a.v);
        float manifoldImpulse = 0;
        uint count = c.info & CONSTRAINT_POINTS;
        for (uint i = 0; i < count; ++i)
        {
            float3 rA, rB;
            anchorsOf(c, u, i, rA, rB);
            float s = normalSeparation + (dot(turnedB, rB) - dot(turnedA, rA)) + u.separation[i];
            bool separated = s > 0;
            float bias = separated ? s * params.invH : max(biasRate * s, -params.contactSpeed);
            float3 uA = cross(rA, normal), uB = cross(rB, normal);
            float vn = linearVelocity + (dot(uB, b.w) - dot(uA, a.w));
            float negImpulse = u.normalMass[i] * ((separated ? 1 : massScale) * vn + bias) +
                               (separated ? 0 : impulseScale) * held[i];
            float impulse = max(-negImpulse, -held[i]);
            held[i] += impulse;
            linearVelocity += invMass * impulse;
            manifoldImpulse += impulse;
            a.w -= impulse * mulSym(iA, uA);
            b.w += impulse * mulSym(iB, uB);
        }
        impulses[mi].normal = held;
        a.v -= a.invMass * manifoldImpulse * normal;
        b.v += b.invMass * manifoldImpulse * normal;
        if ((c.info >> CONSTRAINT_MORE_SHIFT) == 0)
            break;
    }
}

// The non-penetration constraints without bias, rolling resistance and friction. The impulses then are what the
// next substep starts with.
void relaxBodies(uint first, Constraint c, inout State a, inout State b)
{
    Sym3 iA = inertiaOf(a), iB = inertiaOf(b);
    float4 dqA = turnOf(a), dqB = turnOf(b);
    float3 dp = b.dp - a.dp;
    float invMass = a.invMass + b.invMass;

    for (uint mi = first;; c = constraints[++mi])
    {
        FrictionConstraint f = frictionConstraints[mi];
        Impulses held = impulses[mi];
        Contacts u = unpackContacts(c, invMass);
        float3 normal = u.normal;
        float3 t1 = perp(normal);
        float3 t2 = cross(t1, normal);
        float4 center = unpackHalves(f.center), mass = massUnit(invMass) * unpackHalves(f.mass);
        float3 centerA = center.xyz + u.offsetA, centerB = center.xyz + u.offsetB;
        float frictionLimit = center.w, rollingResistance = unpackHalves(uint2(f.materials, 0)).y;
        float normalSeparation = dot(normal, dp);
        // (how the normal turns as seen from the bodies)
        float3 turnedA = invRotate(dqA, normal) - normal, turnedB = invRotate(dqB, normal) - normal;
        float3 dv = b.v - a.v;
        float linearVelocity = dot(normal, dv);
        float manifoldImpulse = 0, totalNormal = 0, twistLimit = 0;
        uint count = c.info & CONSTRAINT_POINTS;
        for (uint i = 0; i < count; ++i)
        {
            float3 rA, rB;
            anchorsOf(c, u, i, rA, rB);
            float s = normalSeparation + (dot(turnedB, rB) - dot(turnedA, rA)) + u.separation[i];
            float bias = max(0, s * params.invH);
            float3 uA = cross(rA, normal), uB = cross(rB, normal);
            float vn = linearVelocity + (dot(uB, b.w) - dot(uA, a.w));
            float impulse = max(-u.normalMass[i] * (vn + bias), -held.normal[i]);
            float newImpulse = held.normal[i] + impulse;
            held.normal[i] = newImpulse;
            held.totalNormal[i] += newImpulse;
            totalNormal += newImpulse;
            twistLimit += length(rA - centerA) * newImpulse;
            linearVelocity += invMass * impulse;
            manifoldImpulse += impulse;
            a.w -= impulse * mulSym(iA, uA);
            b.w += impulse * mulSym(iB, uB);
        }

        if (rollingResistance > 0)
        {
            float3 rolling = held.rolling + mulSym(invertSym(addSym(iA, iB)), a.w - b.w);
            float limit = rollingResistance * totalNormal;
            float l = dot(rolling, rolling);
            if (l > limit * limit + FLT_EPS)
                rolling *= limit / (sqrt(l) + FLT_EPS);
            a.w -= mulSym(iA, rolling - held.rolling);
            b.w += mulSym(iB, rolling - held.rolling);
            held.rolling = rolling;
        }

        // (friction goes last: stacks are steadier)
        {
            float limit = frictionLimit * twistLimit;
            float impulse = -mass.w * dot(normal, b.w - a.w);
            float twist = clamp(held.twist + impulse, -limit, limit);
            impulse = twist - held.twist;
            held.twist = twist;
            a.w -= impulse * mulSym(iA, normal);
            b.w += impulse * mulSym(iB, normal);
        }
        {
            float3 dw = cross(b.w, centerB) - cross(a.w, centerA);
            float2 vt = float2(dot(t1, dv + dw), dot(t2, dv + dw)) - unpackHalves(uint2(f.tangentVelocity, 0)).xy;
            float2 friction = held.friction - float2(mass.x * vt.x + mass.y * vt.y, mass.y * vt.x + mass.z * vt.y);
            float limit = frictionLimit * totalNormal;
            float l = dot(friction, friction);
            if (l > limit * limit)
                friction *= limit / (sqrt(l) + FLT_EPS);
            float2 delta = friction - held.friction;
            held.friction = friction;
            float3 P = delta.x * t1 + delta.y * t2;
            a.w -= mulSym(iA, cross(centerA, P));
            b.w += mulSym(iB, cross(centerB, P));
            P += manifoldImpulse * normal;
            a.v -= a.invMass * P;
            b.v += b.invMass * P;
        }
        impulses[mi] = held;
        if ((c.info >> CONSTRAINT_MORE_SHIFT) == 0)
            break;
    }
}

// (All that could bounce, or none of them when nothing does: COUNTER_RESTITUTION. One solved by itself here would push
// a chip that lies under a slab against contacts that no longer hold it.)
bool mayBounce(uint first)
{
    return params.propagateRestitution != 0 || (constraints[first].info & CONSTRAINT_BOUNCY) != 0;
}

void restituteBodies(uint first, Constraint c, inout State a, inout State b)
{
    float restitution = unpackHalves(uint2(frictionConstraints[first].materials, 0)).x;
    Sym3 iA = inertiaOf(a), iB = inertiaOf(b);
    float4 dqA = turnOf(a), dqB = turnOf(b);
    float3 dp = b.dp - a.dp;
    float invMass = a.invMass + b.invMass;
    for (uint mi = first;; c = constraints[++mi])
    {
        Impulses held = impulses[mi];
        float4 relativeVelocity = unpackHalves(frictionConstraints[mi].relativeVelocity);
        float4 restituted = unpackHalves(uint2(held.restitution0, held.restitution1));
        Contacts u = unpackContacts(c, invMass);
        float3 normal = u.normal;
        float normalSeparation = dot(normal, dp);
        // (how the normal turns as seen from the bodies)
        float3 turnedA = invRotate(dqA, normal) - normal, turnedB = invRotate(dqB, normal) - normal;
        uint count = c.info & CONSTRAINT_POINTS;
        for (uint i = 0; i < count; ++i)
        {
            float3 rA, rB;
            anchorsOf(c, u, i, rA, rB);
            float mass = u.normalMass[i];
            float s = normalSeparation + (dot(turnedB, rB) - dot(turnedA, rA)) + u.separation[i];
            float compression = held.totalNormal[i] - restituted[i];
            bool armed = restitution > 0 && relativeVelocity[i] < -params.restitutionThreshold && compression > 0;
            float bias = armed ? restitution * relativeVelocity[i] : max(0, s * params.invH);
            float vn = dot(b.v + cross(b.w, rB) - a.v - cross(a.w, rA), normal);
            float impulse = max(held.normal[i] - mass * (vn + bias), 0) - held.normal[i];
            float approach = min(max(-mass * vn, 0), max(impulse, 0));
            float allowance = restitution * (compression + approach) - restituted[i];
            if (armed)
                impulse = min(impulse, approach + max(allowance, 0));
            held.normal[i] += impulse;
            restituted[i] += impulse - approach;
            held.totalNormal[i] += impulse;
            float3 P = impulse * normal;
            a.w -= mulSym(iA, cross(rA, P));
            a.v -= a.invMass * P;
            b.w += mulSym(iB, cross(rB, P));
            b.v += b.invMass * P;
        }
        uint2 packed = packHalves(restituted);
        held.restitution0 = packed.x;
        held.restitution1 = packed.y;
        impulses[mi] = held;
        if ((c.info >> CONSTRAINT_MORE_SHIFT) == 0)
            break;
    }
}
