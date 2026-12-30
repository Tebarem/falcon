// Deterministic Box3D TGS-Soft contact constraints (100% det_math.slang).
// Supports 1-point fast paths (spheres/capsules), multi-point manifolds (OBBs/hulls),
// and mass-split degree scaling for unconditionally stable cross-tile Jacobi boundary contacts.
#pragma once
#include "physics_types.slang"

float invOr0(float x)
{
    return x > 0.0 ? detRcp(x) : 0.0;
}

float massUnit(float invMass)
{
    return invMass > 0.0 ? detRcp(invMass) : 1.0;
}

struct Contacts
{
    float3 normal;
    float3 offsetA, offsetB;
    float4 separation, normalMass;
};

Contacts unpackContacts(Constraint c, float invMass)
{
    Contacts u;
    u.normal = detUnpackNormal(c.normal);
    float3 offset = detUnpackHalves(c.offset).xyz;
    bool onB = (c.info & CONSTRAINT_ANCHOR_B) != 0u;
    u.offsetA = onB ? -offset : float3(0.0, 0.0, 0.0);
    u.offsetB = onB ? float3(0.0, 0.0, 0.0) : offset;
    u.separation = detUnpackHalves(c.separation);
    u.normalMass = massUnit(invMass) * detUnpackHalves(c.normalMass);
    return u;
}

void anchorsOf(Constraint c, Contacts u, uint i, out float3 rA, out float3 rB)
{
    float3 even, odd;
    detUnpackPair(c.anchors(i >> 1u), even, odd);
    float3 anchor = (i & 1u) != 0u ? odd : even;
    rA = anchor + u.offsetA;
    rB = anchor + u.offsetB;
}

// Integrate position and orientation for one substep (pure LDS-friendly helper). Returns dq.w >= 0.
float moveBodyState(inout uint bodyFlags, inout State s, out float3 capDV, out float3 capDW)
{
    capDV = float3(0.0, 0.0, 0.0);
    capDW = float3(0.0, 0.0, 0.0);
    bool capped = false;
    float3 v = s.v, w = s.w;
    float vv = detDot(s.v, s.v);
    float maxL2 = params.maxLinearSpeed * params.maxLinearSpeed;
    if (vv > maxL2)
    {
        s.v *= params.maxLinearSpeed * detRsqrt(vv);
        capped = true;
    }
    float ww = detDot(s.w, s.w);
    float maxA2 = params.maxAngularSpeed * params.maxAngularSpeed;
    if (ww > maxA2 && (bodyFlags & BODY_FAST_ROTATION) == 0u)
    {
        s.w *= params.maxAngularSpeed * detRsqrt(ww);
        capped = true;
    }
    if (capped)
    {
        bodyFlags |= BODY_SPEED_CAPPED;
        capDV = s.v - v;
        capDW = s.w - w;
    }
    s.dp += params.h * s.v;
    float4 dq = turnOf(s);
    dq = detNormalizeQuat(dq + mulQuat(float4(0.5 * params.h * s.w, 0.0), dq));
    s.dq = dq.w < 0.0 ? -dq.xyz : dq.xyz;
    return abs(dq.w);
}

// Unified push (single compact function: avoids 2x inlining bloat in tileSubstep).
void pushBodies(Constraint c, inout Impulses held, inout State a, inout State b, float4 dqA, float4 dqB, float scale,
                out float3 dvA, out float3 dwA, out float3 dvB, out float3 dwB)
{
    uint count = c.info & CONSTRAINT_POINTS;
    Sym3 iA = inertiaOf(a), iB = inertiaOf(b);
    bool isStatic = (c.info & CONSTRAINT_STATIC) != 0u;
    float biasRate = isStatic ? params.staticBias : params.dynamicBias;
    float massScale = isStatic ? params.staticMass : params.dynamicMass;
    float impulseScale = isStatic ? params.staticImpulse : params.dynamicImpulse;
    float invMass = a.invMass + b.invMass;
    Contacts u = unpackContacts(c, invMass);
    float3 normal = u.normal;
    float normalSeparation = detDot(normal, b.dp - a.dp);
    float3 turnedA = invRotate(dqA, normal) - normal;
    float3 turnedB = invRotate(dqB, normal) - normal;
    float linearVelocity = detDot(normal, b.v - a.v);
    float manifoldImpulse = 0.0;
    float3 dAw = float3(0.0, 0.0, 0.0), dBw = float3(0.0, 0.0, 0.0);

    for (uint i = 0u; i < count; ++i)
    {
        float3 rA, rB;
        anchorsOf(c, u, i, rA, rB);
        float s = normalSeparation + (detDot(turnedB, rB) - detDot(turnedA, rA)) + u.separation[i];
        bool separated = s > 0.0;
        float bias = separated ? s * params.invH : max(biasRate * s, -params.contactSpeed);
        float3 uA = detCross(rA, normal), uB = detCross(rB, normal);
        float vn = linearVelocity + (detDot(uB, b.w + dBw) - detDot(uA, a.w + dAw));
        float negImpulse = u.normalMass[i] * ((separated ? 1.0 : massScale) * vn + bias) +
                           (separated ? 0.0 : impulseScale) * held.normal[i];
        float impulse = max(-negImpulse, -held.normal[i]);
        float sImp = impulse * scale;
        held.normal[i] += sImp;
        linearVelocity += invMass * sImp;
        manifoldImpulse += sImp;
        dAw -= sImp * mulSym(iA, uA);
        dBw += sImp * mulSym(iB, uB);
    }
    dvA = -a.invMass * manifoldImpulse * normal;
    dvB = b.invMass * manifoldImpulse * normal;
    dwA = dAw;
    dwB = dBw;
    a.v += dvA;
    b.v += dvB;
    a.w += dwA;
    b.w += dwB;
}

// Unified relax (no bias, rolling resistance, twist for count > 1, friction).
void relaxBodies(Constraint c, FrictionConstraint f, inout Impulses held, inout State a, inout State b, float4 dqA, float4 dqB, float scale,
                 out float3 dvA, out float3 dwA, out float3 dvB, out float3 dwB)
{
    uint count = c.info & CONSTRAINT_POINTS;
    Sym3 iA = inertiaOf(a), iB = inertiaOf(b);
    float invMass = a.invMass + b.invMass;
    Contacts u = unpackContacts(c, invMass);
    float3 normal = u.normal;
    float3 t1 = perp(normal);
    float3 t2 = detCross(t1, normal);
    float4 center = detUnpackHalves(f.center);
    float4 mass = massUnit(invMass) * detUnpackHalves(f.mass);
    float3 centerA = center.xyz + u.offsetA;
    float3 centerB = center.xyz + u.offsetB;
    float frictionLimit = center.w;
    float rollingResistance = detUnpackHalves(uint2(f.materials, 0u)).y;
    float normalSeparation = detDot(normal, b.dp - a.dp);
    float3 turnedA = invRotate(dqA, normal) - normal;
    float3 turnedB = invRotate(dqB, normal) - normal;
    float linearVelocity = detDot(normal, b.v - a.v);
    float manifoldImpulse = 0.0, totalNormal = 0.0, twistLimit = 0.0;
    float3 dAw = float3(0.0, 0.0, 0.0), dBw = float3(0.0, 0.0, 0.0);

    for (uint i = 0u; i < count; ++i)
    {
        float3 rA, rB;
        anchorsOf(c, u, i, rA, rB);
        float s = normalSeparation + (detDot(turnedB, rB) - detDot(turnedA, rA)) + u.separation[i];
        float bias = max(0.0, s * params.invH);
        float3 uA = detCross(rA, normal), uB = detCross(rB, normal);
        float vn = linearVelocity + (detDot(uB, b.w + dBw) - detDot(uA, a.w + dAw));
        float impulse = max(-u.normalMass[i] * (vn + bias), -held.normal[i]);
        float sImp = impulse * scale;
        float newImp = held.normal[i] + sImp;
        held.normal[i] = newImp;
        held.totalNormal[i] += newImp;
        totalNormal += newImp;
        if (count > 1u)
            twistLimit += detLength(rA - centerA) * newImp;
        linearVelocity += invMass * sImp;
        manifoldImpulse += sImp;
        dAw -= sImp * mulSym(iA, uA);
        dBw += sImp * mulSym(iB, uB);
    }

    if (rollingResistance > 0.0)
    {
        float3 rolling = held.rolling + mulSym(invertSym(addSym(iA, iB)), (a.w + dAw) - (b.w + dBw));
        float limit = rollingResistance * totalNormal;
        float l = detDot(rolling, rolling);
        if (l > limit * limit + FLT_EPS)
            rolling *= detDiv(limit, detSqrt(l) + FLT_EPS);
        float3 dR = scale * (rolling - held.rolling);
        dAw -= mulSym(iA, dR);
        dBw += mulSym(iB, dR);
        held.rolling += dR;
    }

    if (count > 1u)
    {
        float limit = frictionLimit * twistLimit;
        float impulse = -mass.w * detDot(normal, (b.w + dBw) - (a.w + dAw));
        float twist = clamp(held.twist + impulse, -limit, limit);
        float sTwist = scale * (twist - held.twist);
        held.twist += sTwist;
        dAw -= sTwist * mulSym(iA, normal);
        dBw += sTwist * mulSym(iB, normal);
    }

    float3 P = manifoldImpulse * normal;
    {
        float3 vA_t = a.v - a.invMass * P;
        float3 vB_t = b.v + b.invMass * P;
        float3 dw = detCross(b.w + dBw, centerB) - detCross(a.w + dAw, centerA);
        float2 tv = detUnpackHalves(uint2(f.tangentVelocity, 0u)).xy;
        float2 vt = float2(detDot(t1, (vB_t - vA_t) + dw), detDot(t2, (vB_t - vA_t) + dw)) - tv;
        float2 friction = held.friction - float2(mass.x * vt.x + mass.y * vt.y, mass.y * vt.x + mass.z * vt.y);
        float limit = frictionLimit * totalNormal;
        float fl = detDot(friction, friction);
        if (fl > limit * limit)
            friction *= detDiv(limit, detSqrt(fl) + FLT_EPS);
        float2 delta = scale * (friction - held.friction);
        held.friction += delta;
        float3 Pf = delta.x * t1 + delta.y * t2;
        dAw -= mulSym(iA, detCross(centerA, Pf));
        dBw += mulSym(iB, detCross(centerB, Pf));
        P += Pf;
    }

    dvA = -a.invMass * P;
    dvB = b.invMass * P;
    dwA = dAw;
    dwB = dBw;
    a.v += dvA;
    b.v += dvB;
    a.w += dwA;
    b.w += dwB;
}

void restituteBodies(Constraint c, FrictionConstraint f, inout Impulses held, inout State a, inout State b, float scale,
                     out float3 dvA, out float3 dwA, out float3 dvB, out float3 dwB)
{
    float restitution = detUnpackHalves(uint2(f.materials, 0u)).x;
    Sym3 iA = inertiaOf(a), iB = inertiaOf(b);
    float4 dqA = turnOf(a), dqB = turnOf(b);
    float invMass = a.invMass + b.invMass;
    float4 relVel = detUnpackHalves(f.relativeVelocity);
    float4 restituted = detUnpackHalves(uint2(held.restitution0, held.restitution1));
    Contacts u = unpackContacts(c, invMass);
    float3 normal = u.normal;
    float normalSeparation = detDot(normal, b.dp - a.dp);
    float3 turnedA = invRotate(dqA, normal) - normal;
    float3 turnedB = invRotate(dqB, normal) - normal;
    uint count = c.info & CONSTRAINT_POINTS;
    float3 dAv = float3(0.0, 0.0, 0.0), dBv = float3(0.0, 0.0, 0.0);
    float3 dAw = float3(0.0, 0.0, 0.0), dBw = float3(0.0, 0.0, 0.0);

    for (uint i = 0u; i < count; ++i)
    {
        float3 rA, rB;
        anchorsOf(c, u, i, rA, rB);
        float m = u.normalMass[i];
        float s = normalSeparation + (detDot(turnedB, rB) - detDot(turnedA, rA)) + u.separation[i];
        float compression = held.totalNormal[i] - restituted[i];
        bool armed = restitution > 0.0 && relVel[i] < -params.restitutionThreshold && compression > 0.0;
        float bias = armed ? restitution * relVel[i] : max(0.0, s * params.invH);
        float vn = detDot((b.v + dBv + detCross(b.w + dBw, rB)) - (a.v + dAv + detCross(a.w + dAw, rA)), normal);
        float impulse = max(held.normal[i] - m * (vn + bias), 0.0) - held.normal[i];
        float approach = min(max(-m * vn, 0.0), max(impulse, 0.0));
        float allowance = restitution * (compression + approach) - restituted[i];
        if (armed)
            impulse = min(impulse, approach + max(allowance, 0.0));
        float scaledImp = impulse * scale;
        held.normal[i] += scaledImp;
        restituted[i] += (impulse - approach) * scale;
        held.totalNormal[i] += scaledImp;
        float3 P = scaledImp * normal;
        dAv -= a.invMass * P;
        dBv += b.invMass * P;
        dAw -= mulSym(iA, detCross(rA, P));
        dBw += mulSym(iB, detCross(rB, P));
    }
    uint2 packed = detPackHalves(restituted);
    held.restitution0 = packed.x;
    held.restitution1 = packed.y;
    dvA = dAv;
    dvB = dBv;
    dwA = dAw;
    dwB = dBw;
    a.v += dvA;
    b.v += dvB;
    a.w += dwA;
    b.w += dwB;
}

// Compute warm-start velocity delta for a constraint's two bodies.
void computeWarmDelta(Constraint c, FrictionConstraint f, Impulses s, State stateA, State stateB,
                      out float3 dvA, out float3 dwA, out float3 dvB, out float3 dwB)
{
    float invMass = stateA.invMass + stateB.invMass;
    Sym3 iA = inertiaOf(stateA), iB = inertiaOf(stateB);
    Contacts u = unpackContacts(c, invMass);
    float3 normal = u.normal;
    float3 t1 = perp(normal);
    float3 t2 = detCross(t1, normal);
    float3 center = detUnpackHalves(f.center).xyz;
    float3 centerA = center + u.offsetA;
    float3 centerB = center + u.offsetB;
    float3 friction = s.friction.x * t1 + s.friction.y * t2;
    float3 turn = s.twist * normal + s.rolling;
    float3 P = friction;
    float3 momentA = detCross(centerA, friction) + turn;
    float3 momentB = detCross(centerB, friction) + turn;
    uint count = c.info & CONSTRAINT_POINTS;
    for (uint j = 0u; j < count; ++j)
    {
        float3 rA, rB;
        anchorsOf(c, u, j, rA, rB);
        P += s.normal[j] * normal;
        momentA += s.normal[j] * detCross(rA, normal);
        momentB += s.normal[j] * detCross(rB, normal);
    }
    dvA = -stateA.invMass * P;
    dwA = -mulSym(iA, momentA);
    dvB = stateB.invMass * P;
    dwB = mulSym(iB, momentB);
}
