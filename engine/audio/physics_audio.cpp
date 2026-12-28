#include "audio/physics_audio.h"

#include "audio/audio_system.h"
#include "core/profile.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace fx {

namespace {

constexpr uint32_t kImpactsPerFrame = 8, kRinging = 48;
constexpr uint32_t kRubble = 10, kSliding = 8;  // loops at once
constexpr uint32_t kGroups = 48;           // of hits, and of what slides or rolls
constexpr size_t kLookedAt = 256;          // hits (and sliding contacts) a step whose surfaces are looked up
constexpr double kWindow = 0.06;           // s: a group's hits within are one
constexpr float kRange = 60.0f, kFarthest = 240.0f;  // m: nothing sounds beyond; a group as loud as four, beyond the other
constexpr float kFew = 4.0f, kMany = 12.0f;  // hits in a window: up to there one impact, from there on rubble
constexpr float kLoudestRubble = 0.08f, kLoudestSliding = 0.04f;  // all of them together, as they arrive (RMS; 1: full scale)
constexpr float kLoopRms = 0.15f;          // a scrape's or a roll's, about

// The mass that meets the hit: two moving bodies, their reduced mass; one, its own.
float hitMass(const ContactSide& a, const ContactSide& b)
{
    if (a.mass > 0.0f && b.mass > 0.0f)
        return a.mass * b.mass / (a.mass + b.mass);
    return std::max(a.mass, b.mass);
}
float massLoudness(float mass) { return 0.55f + 0.45f * std::clamp(std::log2(1.0f + mass) / 6.0f, 0.0f, 1.0f); }
float massPitch(float mass) { return std::clamp(1.3f - 0.08f * std::log2(1.0f + mass), 0.7f, 1.5f); }

uint32_t mix(uint64_t a, uint64_t b)
{
    uint64_t h = a * 0x9e3779b97f4a7c15ull ^ (b + 0x632be59bd9b4e019ull);
    h ^= h >> 31;
    return uint32_t(h * 0xbf58476d1ce4e5b9ull >> 32);
}

// How far apart what is one group may be, that far from the listener.
float groupRadius(float distance) { return std::clamp(0.2f * distance, 1.5f, 10.0f); }
float reach(float gain) { return std::clamp(gain, 1.0f, kFarthest / kRange); }
// Many things around a middle: from within or near them, not as loud as if all were there.
float spread(float distance, float radius)
{
    const float d = std::max(distance, 1.0f);
    return d / std::sqrt(d * d + radius * radius);
}

struct Heard {  // a hit or a sliding contact (its index)
    uint32_t index;
    float loudness, distance;
};
// Of many only the loudest are looked at: how much power each of them has to stand for, itself and the others.
float keepLoudest(std::vector<Heard>& all)
{
    if (all.size() <= kLookedAt)
        return 1.0f;
    std::nth_element(all.begin(), all.begin() + kLookedAt, all.end(), [](const Heard& x, const Heard& y) {
        return x.loudness != y.loudness ? x.loudness > y.loudness : x.index < y.index;
    });
    float power = 0.0f, kept = 0.0f;
    for (size_t i = 0; i < all.size(); ++i) {
        power += all[i].loudness * all[i].loudness;
        kept = i < kLookedAt ? power : kept;
    }
    all.resize(kLookedAt);
    std::sort(all.begin(), all.end(), [](const Heard& x, const Heard& y) { return x.index < y.index; });
    return power / kept;
}

template <typename Group, typename Same>
Group* nearestGroup(std::vector<Group>& groups, float3 point, float radius, const Same& same)
{
    Group *nearest = nullptr, *any = nullptr;
    float best = 1e30f;
    for (Group& g : groups) {
        if (!same(g))
            continue;
        const float d = length(g.position - point);
        if (d < best) {
            best = d;
            any = &g;
            if (d < radius)
                nearest = &g;
        }
    }
    if (nearest)
        return nearest;
    if (groups.size() < kGroups) {
        groups.emplace_back();
        groups.back().position = point;
        return &groups.back();
    }
    return any;  // (too many: the nearest that sounds like it, if there is one)
}

}  // namespace

PhysicsAudio::Side PhysicsAudio::sideOf(const ContactSide& side, float3 point, AudioSystem& audio)
{
    const uint64_t key = audio.surfaceKey(side, point);
    if (const auto it = sides_.find(key); it != sides_.end())
        return it->second;
    SurfaceSound s = audio.surfaceOf(side, point);
    Side r;
    r.gain = s.gain;
    r.pitch = s.pitch;
    s.gain = s.pitch = 1.0f;
    r.surface = uint32_t(std::find(surfaces_.begin(), surfaces_.end(), s) - surfaces_.begin());
    if (r.surface == surfaces_.size()) {
        surfaces_.push_back(std::move(s));
        rubble_.push_back(nullptr);
    }
    sides_[key] = r;
    return r;
}

void PhysicsAudio::addHit(const Side& side, const PhysicsImpact& hit, float gain, float pitch, float count, float each, float distance,
                          double time)
{
    HitGroup* const g = nearestGroup(hits_, hit.point, groupRadius(distance), [&](const HitGroup& o) { return o.surface == side.surface; });
    if (!g)
        return;
    g->surface = side.surface;
    if (g->hits == 0.0f && g->quiet)
        g->end = time;
    float power = gain * gain;
    // A pair that hits again within the window (it rattles) is as loud as its loudest hit.
    const uint32_t n = std::min(g->pairCount, uint32_t(std::size(g->pairs)));
    for (uint32_t i = 0; i < n; ++i)
        if (g->pairs[i] == hit.pair) {
            const float more = std::max(power - g->pairPower[i], 0.0f);
            g->pairPower[i] += more;
            power = more;
            count = 0.0f;
            break;
        }
    if (count > 0.0f && n < std::size(g->pairs)) {
        g->pairs[n] = hit.pair;
        g->pairPower[n] = power;
        ++g->pairCount;
    }
    g->hits += count;
    power *= each;
    g->power += power;
    g->loudest = std::max(g->loudest, gain * gain);
    g->pitch += pitch * power;
    g->middle = g->middle + hit.point * power;
}

void PhysicsAudio::updateHits(const PhysicsWorld& physics, AudioSystem& audio, float3 listener, double time)
{
    std::vector<Heard> hits;
    const std::vector<PhysicsImpact>& impacts = physics.impacts();
    for (size_t i = 0; i < impacts.size(); ++i) {
        const PhysicsImpact& h = impacts[i];
        if (h.speed < 0.3f)
            continue;
        const float distance = length(h.point - listener);
        const float loudness = std::clamp((h.speed - 0.3f) / 5.0f, 0.0f, 1.3f) * massLoudness(hitMass(h.a, h.b));
        if (distance < kFarthest && loudness > 0.01f)
            hits.push_back({uint32_t(i), loudness, distance});
    }
    stats_.hits += hits.size();
    const float each = keepLoudest(hits);
    for (const Heard& hit : hits) {
        const PhysicsImpact& h = impacts[hit.index];
        const Side sides[2] = {sideOf(h.a, h.point, audio), sideOf(h.b, h.point, audio)};
        const float mass = hitMass(h.a, h.b);
        const float count = sides[0].surface == sides[1].surface ? 0.5f * each : each;  // (both in one group: one hit)
        for (int side = 0; side < 2; ++side) {
            const Side& s = sides[side];
            const float gain = hit.loudness * s.gain * (0.25f + 0.75f * surfaces_[sides[1 - side].surface].hardness);
            if (gain < 0.02f)
                continue;
            const float own = (side ? h.b : h.a).mass;
            // (both sides alike: two different sounds of one hit)
            PhysicsImpact one = h;
            one.pair = h.pair * 2 + uint64_t(side);
            addHit(s, one, gain, s.pitch * massPitch(own > 0.0f ? own : mass), count, each, hit.distance, time);
        }
    }

    // The groups whose window is over: one impact each, the loudest first.
    std::erase_if(impacts_, [&](AudioVoice v) { return !audio.playing(v); });
    struct Due {
        uint32_t group;
        float arrives;
    };
    std::vector<Due> due;
    for (size_t i = 0; i < hits_.size(); ++i)
        if (time >= hits_[i].end)
            due.push_back({uint32_t(i), std::sqrt(hits_[i].power) / std::max(length(hits_[i].position - listener), 1.0f)});
    std::stable_sort(due.begin(), due.end(), [](const Due& x, const Due& y) { return x.arrives > y.arrives; });
    uint32_t played = 0;
    for (const Due& d : due) {
        HitGroup& g = hits_[d.group];
        g.density += (g.hits - g.density) * 0.4f;
        const float t = std::clamp((std::max(g.density, 0.5f * g.hits) - kFew) / (kMany - kFew), 0.0f, 1.0f);
        const float many = t * t * (3.0f - 2.0f * t);
        const float seconds = std::max(float(time - g.begin), float(kWindow));
        float rest = many * g.power;  // the rubble's
        if (g.power > 0.0f) {
            const float3 middle = g.middle * (1.0f / g.power);
            const float pitch = g.pitch / g.power;
            g.position = g.position + (middle - g.position) * (g.hits > 1.5f ? 0.3f : 1.0f);
            g.rubblePitch += (pitch - g.rubblePitch) * 0.2f;
            const float loudest = std::min(g.loudest, g.power);
            const float distance = length(middle - listener);
            // (as loud as all of them, but not beyond what one may be up close)
            const float most = std::clamp(0.5f * distance, std::sqrt(loudest), 4.0f);
            const float gain = std::min(std::sqrt(loudest + (1.0f - many) * (g.power - loudest)), most);
            if (time >= g.nextImpact && played < kImpactsPerFrame && impacts_.size() < kRinging && gain > 0.02f &&
                distance < kRange * reach(gain)) {
                if (const AudioVoice v = audio.playSurface(surfaces_[g.surface], SurfaceKind::Impact, middle, gain, pitch,
                                                           mix(g.pairs[0], frame_), reach(gain))) {
                    impacts_.push_back(v);
                    ++stats_.impacts;
                    ++played;
                    rest = many * (g.power - loudest);
                    g.nextImpact = time + double(many) * 0.2;
                }
            }
        }
        g.wanted = rest / seconds;
        g.quiet = g.hits == 0.0f;
        g.power = g.loudest = g.pitch = g.hits = 0.0f;
        g.middle = {0, 0, 0};
        g.pairCount = 0;
        g.begin = time;
        g.end = time + kWindow;
    }
}

void PhysicsAudio::updateMotions(const PhysicsWorld& physics, AudioSystem& audio, float3 listener, double time)
{
    if (physics.motionsRevision() == motionsRevision_)
        return;  // (no step since)
    // The frame after the step's: that one has the step's results to give out (never two in a row).
    motionsWait_ = !motionsWait_;
    if (motionsWait_)
        return;
    motionsRevision_ = physics.motionsRevision();
    for (MotionGroup& g : motions_) {
        g.power = g.pitch = 0.0f;
        g.middle = {0, 0, 0};
        g.count = 0;
    }
    std::vector<Heard> heard;
    const std::vector<PhysicsContactMotion>& motions = physics.motions();
    for (size_t i = 0; i < motions.size(); ++i) {
        const PhysicsContactMotion& m = motions[i];
        const float distance = length(m.point - listener);
        const bool roll = m.roll > 0.15f;
        if (distance > kFarthest || (!roll && (m.slip < 0.15f || m.force < 1.0f)))
            continue;
        const float speed = roll ? m.roll : m.slip, mass = std::max(hitMass(m.a, m.b), 0.1f);
        const float press = roll ? 1.0f : std::clamp(std::sqrt(m.force / (mass * 9.81f)), 0.3f, 1.5f);
        const float level = std::clamp(speed / 4.0f, 0.0f, 1.0f) * press * massLoudness(mass);
        heard.push_back({uint32_t(i), level, distance});
    }
    const float each = keepLoudest(heard);
    for (const Heard& h : heard) {
        const PhysicsContactMotion& m = motions[h.index];
        const bool roll = m.roll > 0.15f;
        const float speed = roll ? m.roll : m.slip;
        // Whose sounds play: the still (or heavier) side's.
        const bool aStill = m.a.mass == 0.0f || (m.b.mass > 0.0f && m.a.mass > m.b.mass);
        const Side s = sideOf(aStill ? m.a : m.b, m.point, audio), other = sideOf(aStill ? m.b : m.a, m.point, audio);
        const float gain = h.loudness * s.gain * (0.3f + 0.7f * surfaces_[other.surface].hardness);
        if (gain < 0.005f)
            continue;
        MotionGroup* const g = nearestGroup(motions_, m.point, groupRadius(h.distance),
                                            [&](const MotionGroup& o) { return o.surface == s.surface && o.roll == roll; });
        if (!g)
            continue;
        g->surface = s.surface;
        g->roll = roll;
        const float power = gain * gain * each;
        g->power += power;
        g->pitch += std::clamp(0.7f + 0.15f * speed, 0.7f, 1.6f) * s.pitch * power;
        g->middle = g->middle + m.point * power;
        ++g->count;
        g->seen = time;
    }
}

// The rubble, the scrapes and the rolls: the loudest play, and together only so loud.
void PhysicsAudio::updateLoops(AudioSystem& audio, float3 listener, float dt, double time)
{
    const auto follow = [dt](float& now, float wanted, float up, float down) {
        now += (wanted - now) * (1.0f - std::exp(-dt / (wanted > now ? up : down)));
    };
    struct Playing {
        Loop* loop;
        uint32_t surface;
        SurfaceKind kind;
        float3 position;
        float gain, pitch, arrives;  // (arrives: RMS)
    };
    std::vector<Playing> loops;
    for (HitGroup& g : hits_) {
        follow(g.now, g.wanted, 0.04f, 0.2f);
        if (g.now < 1e-4f)
            continue;
        const Rubble*& rubble = rubble_[g.surface];
        if (!rubble)
            rubble = audio.rubble(surfaces_[g.surface]);
        if (!rubble || rubble->power <= 0.0f)
            continue;
        const float distance = length(g.position - listener);
        const float gain = std::sqrt(g.now / rubble->power) * spread(distance, 0.5f * groupRadius(distance));
        loops.push_back({&g.loop, g.surface, SurfaceKind::Rubble, g.position, gain, std::clamp(g.rubblePitch, 0.6f, 1.6f),
                         gain * rubble->rms / std::max(distance, 1.0f)});
    }
    for (MotionGroup& g : motions_) {
        g.wanted = 0.0f;
        if (g.count) {
            const float3 middle = g.middle * (1.0f / g.power);
            // One thing's sound is where it is; that of many doesn't jump with who is loudest.
            const float turn = g.count == 1 ? 1.0f : 1.0f - std::exp(-dt / 0.1f);
            g.position = g.position + (middle - g.position) * turn;
            g.pitchNow = g.loop.voice ? g.pitchNow + (g.pitch / g.power - g.pitchNow) * turn : g.pitch / g.power;
            const float distance = length(middle - listener);
            g.wanted = std::min(std::sqrt(g.power), 4.0f) * (g.count > 2 ? spread(distance, 0.5f * groupRadius(distance)) : 1.0f);
        }
        follow(g.now, g.wanted, 0.02f, 0.1f);
        if (g.now >= (g.loop.voice ? 0.01f : 0.02f))
            loops.push_back({&g.loop, g.surface, g.roll ? SurfaceKind::Roll : SurfaceKind::Scrape, g.position, g.now, g.pitchNow,
                             g.now * kLoopRms / std::max(length(g.position - listener), 1.0f)});
    }
    std::erase_if(loops, [&](const Playing& p) { return length(p.position - listener) > kRange * reach(p.gain); });
    // (those playing stay before others about as loud)
    std::stable_sort(loops.begin(), loops.end(), [](const Playing& x, const Playing& y) {
        return x.arrives * (x.loop->voice ? 1.5f : 1.0f) > y.arrives * (y.loop->voice ? 1.5f : 1.0f);
    });
    // Rubble and what slides each have their share: in a heap falling apart both are heard.
    uint32_t count[2] = {};
    std::erase_if(loops, [&](const Playing& p) {
        const bool rubble = p.kind == SurfaceKind::Rubble;
        return count[rubble]++ >= (rubble ? kRubble : kSliding);
    });
    float all[2] = {};
    for (const Playing& p : loops)
        all[p.kind == SurfaceKind::Rubble] += p.arrives * p.arrives;
    const float quieter[2] = {std::min(kLoudestSliding / std::max(std::sqrt(all[0]), 1e-6f), 1.0f),
                              std::min(kLoudestRubble / std::max(std::sqrt(all[1]), 1e-6f), 1.0f)};
    stats_.loops = stats_.rubble = 0;
    std::vector<const Loop*> kept;
    for (const Playing& p : loops) {
        Loop& l = *p.loop;
        const float gain = p.gain * quieter[p.kind == SurfaceKind::Rubble];
        if (l.voice && audio.playing(l.voice)) {
            audio.setVoice(l.voice, gain, p.pitch, p.position);
        } else {
            l.voice = audio.playSurface(surfaces_[p.surface], p.kind, p.position, gain, p.pitch,
                                        mix(uint64_t(p.surface) << 2 | uint64_t(p.kind), frame_ + kept.size()), kFarthest / kRange);
            if (!l.voice)
                continue;
            stats_.scrapes += p.kind == SurfaceKind::Scrape;
            stats_.rolls += p.kind == SurfaceKind::Roll;
        }
        kept.push_back(&l);
        ++(p.kind == SurfaceKind::Rubble ? stats_.rubble : stats_.loops);
    }
    const auto end = [&](Loop& l) {
        if (l.voice && std::find(kept.begin(), kept.end(), &l) == kept.end()) {
            audio.stop(l.voice, 0.12f);
            l.voice = 0;
        }
    };
    for (HitGroup& g : hits_)
        end(g.loop);
    for (MotionGroup& g : motions_)
        end(g.loop);
    std::erase_if(hits_, [](const HitGroup& g) { return !g.loop.voice && g.hits == 0.0f && g.density < 0.05f && g.now < 1e-4f; });
    std::erase_if(motions_, [&](const MotionGroup& g) { return !g.loop.voice && !g.count && time - g.seen > 0.3; });
}

void PhysicsAudio::update(const PhysicsWorld& physics, AudioSystem& audio, float3 listener, double time)
{
    FX_ZONE_CAT("PhysicsAudio::update", Other);
    ++frame_;
    const float dt = last_ < 0.0 ? 0.0f : float(std::clamp(time - last_, 0.0, 0.25));
    last_ = time;
    if (time - sidesFrom_ > 1.0) {  // (materials change)
        sides_.clear();
        sidesFrom_ = time;
    }
    updateHits(physics, audio, listener, time);
    updateMotions(physics, audio, listener, time);
    updateLoops(audio, listener, dt, time);
}

void PhysicsAudio::stopAll(AudioSystem& audio)
{
    for (const HitGroup& g : hits_)
        if (g.loop.voice)
            audio.stop(g.loop.voice, 0.05f);
    for (const MotionGroup& g : motions_)
        if (g.loop.voice)
            audio.stop(g.loop.voice, 0.05f);
    for (AudioVoice v : impacts_)
        audio.stop(v, 0.05f);
    hits_.clear();
    motions_.clear();
    impacts_.clear();
    surfaces_.clear();
    rubble_.clear();
    sides_.clear();
    last_ = -1.0;
    motionsRevision_ = ~0ull;
    stats_.loops = stats_.rubble = 0;
}

}  // namespace fx
