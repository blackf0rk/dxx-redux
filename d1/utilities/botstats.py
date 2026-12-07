#!/usr/bin/env python3
"""How pilots fly and fight, measured from Descent Connect recordings, for the bot (d1/main/bot.c).

First dump each recording with the engine (a build with no OpenGL runs it with no window: SDL_VIDEODRIVER=dummy):

    d1x-redux -nosound -nomusic -hogdir <descent> -userdir <dir with demos/ and missions/> -pilot x \
        -watch_demo <name>.dem -bot_dump <name>.csv

then:

    python botstats.py <name>.csv[@<pilot>[+<pilot>...]] ... [--json out.json]

Each csv may name the pilots to measure, by name (from the recording's .json, next to the csv) or number; without,
every pilot. The numbers for several dumps of the same pilot are pooled. See bot.c (bot_dump_replay) for the dump.
"""

import bisect
import json
import math
import os
import statistics
import sys
from collections import Counter, defaultdict

WEAPON = {0: 'laser', 1: 'laser', 2: 'laser', 3: 'laser', 8: 'concussion', 9: 'flare', 11: 'vulcan', 12: 'spreadfire',
          13: 'plasma', 14: 'fusion', 15: 'homing', 16: 'proximity', 17: 'smart', 18: 'mega', 19: 'smart blob',
          20: 'spreadfire'}
PRIMARY = {'laser', 'vulcan', 'spreadfire', 'plasma', 'fusion'}
SECONDARY = {'concussion', 'homing', 'proximity', 'smart', 'mega'}
POWERUP = {0: 'extra life', 1: 'energy', 2: 'shield', 3: 'laser', 4: 'blue key', 5: 'red key', 6: 'gold key',
           10: 'missile', 11: 'missile x4', 12: 'quad', 13: 'vulcan', 14: 'spreadfire', 15: 'plasma', 16: 'fusion',
           17: 'proximity', 18: 'homing', 19: 'homing x4', 20: 'smart', 21: 'mega', 22: 'vulcan ammo', 23: 'cloak',
           24: 'turbo', 25: 'invulnerability', 26: 'headlight', 27: 'megawow'}


def v(a):
    return (float(a[0]), float(a[1]), float(a[2]))


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def add(a, b):
    return (a[0] + b[0], a[1] + b[1], a[2] + b[2])


def mul(a, k):
    return (a[0] * k, a[1] * k, a[2] * k)


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def length(a):
    return math.sqrt(dot(a, a))


def norm(a):
    n = length(a)
    return mul(a, 1 / n) if n > 1e-9 else (0.0, 0.0, 0.0)


def angle(a, b):
    na, nb = length(a), length(b)
    if na < 1e-9 or nb < 1e-9:
        return 0.0
    return math.degrees(math.acos(max(-1.0, min(1.0, dot(a, b) / (na * nb)))))


class Ship:
    __slots__ = ('t', 'seg', 'pos', 'f', 'r', 'u', 'vel', 'thrust', 'shields', 'energy', 'primary', 'secondary',
                 'laser', 'flags')


def load(path):
    """Frames (time, {pilot: Ship}), new weapons, powerups gone, kill lines, the last stats line, the level"""
    frames, weapons_by_frame, gone, appeared, kills = [], [], [], [], []
    stats = None
    level = None
    cur_t, cur, cur_w = None, None, None
    with open(path) as fh:
        for line in fh:
            kind, rest = line.rstrip('\n').split(',', 1)
            if kind == 'N':
                t, text = rest.split(',', 1)
                try:
                    j = json.loads(text)
                except ValueError:
                    continue
                if j.get('t') == 'kill':
                    kills.append((float(t), j))
                elif j.get('t') == 'stats':
                    stats = j
                continue
            a = rest.split(',')
            t = float(a[0])
            if kind == 'L':
                level = (a[1], int(a[2]))
                continue
            if t != cur_t:
                cur_t, cur, cur_w = t, {}, []
                frames.append((t, cur))
                weapons_by_frame.append(cur_w)
            if kind == 'P':
                s = Ship()
                s.t = t
                pid = int(a[1])
                s.seg = int(a[2])
                s.pos = v(a[3:6])
                s.f = v(a[6:9])
                s.r = v(a[9:12])
                s.u = cross(s.f, s.r)
                s.vel = v(a[12:15])
                s.thrust = v(a[15:18])
                s.shields = float(a[18])
                s.energy = float(a[19])
                s.primary, s.secondary, s.laser = int(a[20]), int(a[21]), int(a[22])
                s.flags = int(a[23])
                cur[pid] = s
            elif kind == 'W':
                cur_w.append((int(a[1]), int(a[2]), v(a[3:6]), v(a[6:9])))
            elif kind == 'U-':
                gone.append((t, int(a[1]), int(a[2]), v(a[3:6])))
            elif kind == 'U+':
                appeared.append((t, int(a[1]), int(a[2]), v(a[3:6])))
    return frames, weapons_by_frame, gone, appeared, kills, stats, level


def pct(xs, p):
    if not xs:
        return float('nan')
    xs = sorted(xs)
    k = (len(xs) - 1) * p
    lo = int(k)
    hi = min(lo + 1, len(xs) - 1)
    return xs[lo] + (xs[hi] - xs[lo]) * (k - lo)


def summary(xs):
    if not xs:
        return None
    return {'n': len(xs), 'p25': round(pct(xs, .25), 2), 'median': round(pct(xs, .5), 2), 'p75': round(pct(xs, .75), 2),
            'mean': round(sum(xs) / len(xs), 2)}


class Acc:
    """Everything measured for one pilot, pooled over dumps"""

    def __init__(self):
        self.seconds = 0.0
        self.alive_seconds = 0.0
        self.kills = 0
        self.deaths = 0
        self.speed = []
        self.turn = []
        self.fire_dist = defaultdict(list)       # weapon: distance to the foe when fired
        self.fire_lateral = []                   # speed across the ship's nose when firing a primary
        self.fire_strafe_input = 0               # firings with sideways or vertical thrust held
        self.fire_forward_input = 0
        self.fire_back_input = 0
        self.fire_n = 0
        self.lead = []                           # how much of a moving foe's travel the aim allowed for (1: all)
        self.aim_err = []                        # degrees off the right lead when firing a primary in range
        self.aim_err_direct = []
        self.weapon_range = defaultdict(Counter) # range band: weapon fired
        self.shield_radial = defaultdict(list)   # shield band: speed away from the foe (in sight range)
        self.shield_firing = defaultdict(list)
        self.dodge_threat = []                   # speed across an incoming shot's path, under threat
        self.dodge_calm = []                     # the same, with no shot coming
        self.dodge_hit = 0
        self.dodge_n = 0
        self.pickup_order = defaultdict(list)    # powerup: its place among pickups after a respawn
        self.pickup_time = defaultdict(list)     # powerup: seconds after respawn
        self.pickups = Counter()
        self.seg_time = defaultdict(Counter)     # level: segment: seconds
        self.engage_dist = []                    # distance to the foe, while both alive and within 200
        self.closing = []                        # speed toward the foe while fighting (negative: away)
        self.stats_shots = Counter()
        self.stats_hits = Counter()
        self.stats_dmg = Counter()
        self.missile_dist = defaultdict(list)
        self.retreat_pickup = []                 # shields when it went for a shield powerup


STAT_NAMES = None


def foe_of(frame, pid):
    """The nearest other pilot alive"""
    me = frame.get(pid)
    best, bd = None, 1e30
    for q, s in frame.items():
        if q == pid:
            continue
        d = length(sub(s.pos, me.pos))
        if d < bd:
            best, bd = q, d
    return best, bd


def analyse(path, pilots, accs, speeds):
    frames, wframes, gone, appeared, kills, stats, level = load(path)
    times = [f[0] for f in frames]
    lvl = '%s:%d' % level if level else os.path.basename(path)
    meta = os.path.splitext(path)[0] + '.json'
    names = {}
    for cand in (meta,):
        if os.path.exists(cand):
            with open(cand) as fh:
                for p in json.load(fh)['players']:
                    names[p['id']] = p['name']
            break
    all_ids = sorted({p for _, fr in frames for p in fr})
    want = []
    for p in all_ids:
        if not pilots or str(p) in pilots or names.get(p) in pilots:
            want.append(p)
    for p in want:
        accs.setdefault(names.get(p, str(p)), Acc())
    key = {p: names.get(p, str(p)) for p in all_ids}

    duration = times[-1] - times[0] if times else 0
    for p in want:
        a = accs[key[p]]
        a.seconds += duration
    for t, k in kills:
        if k['killer'] in key and k['killer'] in want and k['killer'] != k['killed']:
            accs[key[k['killer']]].kills += 1
        if k['killed'] in want:
            accs[key[k['killed']]].deaths += 1
    if stats:
        for pl in stats['players']:
            if pl['id'] in want:
                a = accs[key[pl['id']]]
                for i, n in enumerate(pl['shots']):
                    a.stats_shots[i] += n
                for i, n in enumerate(pl['hits']):
                    a.stats_hits[i] += n
                for i, n in enumerate(pl['dmg']):
                    a.stats_dmg[i] += n

    # Per frame: speed, turning, where, fighting distance, backing off by shields
    prev = {}
    for i, (t, fr) in enumerate(frames):
        dt = t - times[i - 1] if i else 0.05
        for p in want:
            s = fr.get(p)
            if not s:
                prev.pop(p, None)
                continue
            a = accs[key[p]]
            a.alive_seconds += dt
            sp = length(s.vel)
            a.speed.append(sp)
            a.seg_time[lvl][s.seg] += dt
            ps = prev.get(p)
            if ps and 0 < t - ps.t < 0.2:
                a.turn.append(angle(ps.f, s.f) / (t - ps.t))
            prev[p] = s
            q, d = foe_of(fr, p) if len(fr) > 1 else (None, 1e30)
            if q is None:
                continue
            o = fr[q]
            to = norm(sub(o.pos, s.pos))
            if d < 200:
                a.engage_dist.append(d)
                band = min(int(s.shields // 20) * 20, 100)
                a.shield_radial[band].append(-dot(s.vel, to))
                a.closing.append(dot(s.vel, to))

    # Shots: a weapon seen for the first time, put to the ship it came from (along its path, back a frame or two)
    seen = {}
    firings = []  # (t, pilot, weapon name, ship, foe ship, distance)
    for i, (t, fr) in enumerate(frames):
        for sig, wid, pos, vel in wframes[i]:
            sp = length(vel)
            if sp > 1:
                speeds[WEAPON.get(wid, str(wid))].append(sp)
            if sig in seen and t - seen[sig] < 3:
                seen[sig] = t
                continue
            seen[sig] = t
            back = mul(norm(vel), -1)
            best, bd = None, 12.0
            for p, s in fr.items():
                rel = sub(s.pos, pos)
                along = dot(rel, back)
                if along < -4 or along > sp * 0.12 + 6:
                    continue
                off = length(sub(rel, mul(back, along)))
                if off < bd:
                    best, bd = p, off
            if best is None:
                continue
            firings.append((t, best, WEAPON.get(wid, str(wid)), wid, fr, pos, vel))
    # One firing of several projectiles (quad lasers, spreadfire) counts once
    last = {}
    shots = []
    for t, p, wname, wid, fr, pos, vel in firings:
        k = (p, wname)
        if k in last and t - last[k] < 0.03:
            continue
        last[k] = t
        shots.append((t, p, wname, wid, fr, pos, vel))

    for t, p, wname, wid, fr, pos, vel in shots:
        if p not in want or wname in ('flare', 'smart blob'):
            continue
        a = accs[key[p]]
        s = fr[p]
        q, d = foe_of(fr, p) if len(fr) > 1 else (None, 1e30)
        if q is None:
            continue
        o = fr[q]
        a.fire_dist[wname].append(d)
        band = '0-40' if d < 40 else '40-80' if d < 80 else '80-120' if d < 120 else '120-200' if d < 200 else '200+'
        a.weapon_range[band][wname] += 1
        if wname in SECONDARY:
            a.missile_dist[wname].append(d)
        if wname in PRIMARY and d < 200:
            a.fire_n += 1
            lat = sub(s.vel, mul(s.f, dot(s.vel, s.f)))
            a.fire_lateral.append(length(lat))
            th = s.thrust
            side = abs(dot(th, s.r)) + abs(dot(th, s.u))
            fwd = dot(th, s.f)
            if side > 0.05:
                a.fire_strafe_input += 1
            if fwd > 0.05:
                a.fire_forward_input += 1
            elif fwd < -0.05:
                a.fire_back_input += 1
            # Lead: where the aim points, against where the foe will be when the shot gets there
            wsp = length(vel)
            if wsp > 10:
                tflight = d / wsp
                travel = mul(o.vel, tflight)
                aim_pt = add(s.pos, mul(norm(vel), d))
                off = sub(aim_pt, o.pos)
                direct = angle(norm(vel), sub(o.pos, s.pos))
                ideal = angle(norm(vel), sub(add(o.pos, travel), s.pos))
                if direct < 25:
                    a.aim_err.append(ideal)
                    a.aim_err_direct.append(direct)
                    tl = length(travel)
                    if tl > 4 and direct < 15:
                        # The part of the foe's travel across the line of fire the aim allowed for
                        los = norm(sub(o.pos, s.pos))
                        across = sub(travel, mul(los, dot(travel, los)))
                        al = length(across)
                        if al > 3:
                            off_across = sub(off, mul(los, dot(off, los)))
                            a.lead.append(dot(off_across, across) / (al * al))

    # Dodging: shots by others coming at a pilot (passing within 12 of where they'd be, in the next second)
    for p in want:
        a = accs[key[p]]
        for i, (t, fr) in enumerate(frames):
            s = fr.get(p)
            if not s:
                continue
            threat = None
            for sig, wid, pos, vel in wframes[i]:
                wname = WEAPON.get(wid, '')
                if wname in ('flare', 'proximity', ''):
                    continue
                sp = length(vel)
                if sp < 10:
                    continue
                rel = sub(s.pos, pos)
                dirv = mul(vel, 1 / sp)
                along = dot(rel, dirv)
                if along < 0 or along > sp * 1.0:
                    continue
                off = length(sub(rel, mul(dirv, along)))
                # a shot right at the ship is the ship's own only if it's just leaving it
                if length(rel) < 8:
                    continue
                if off < 12 and (threat is None or along / sp < threat[0]):
                    threat = (along / sp, dirv)
            if threat:
                dirv = threat[1]
                lat = sub(s.vel, mul(dirv, dot(s.vel, dirv)))
                a.dodge_threat.append(length(lat))
            else:
                lat = sub(s.vel, mul(s.f, dot(s.vel, s.f)))
                a.dodge_calm.append(length(lat))

    # Pickups: a powerup gone with a pilot right there; their order after each respawn
    by_t = {}
    for p in want:
        a = accs[key[p]]
        alive_prev = False
        events = []
        for i, (t, fr) in enumerate(frames):
            alive = p in fr
            if alive and not alive_prev:
                events.append(('spawn', t))
            alive_prev = alive
        spawns = [t for k, t in events]
        for t, sig, pid, pos in gone:
            j = bisect.bisect_left(times, t)
            j = min(j, len(frames) - 1)
            fr = frames[j][1]
            s = fr.get(p)
            if not s:
                continue
            if length(sub(s.pos, pos)) > 12:
                continue
            # nobody nearer
            if any(q != p and length(sub(o.pos, pos)) < length(sub(s.pos, pos)) for q, o in fr.items()):
                continue
            name = POWERUP.get(pid, str(pid))
            a.pickups[name] += 1
            k = bisect.bisect_right(spawns, t) - 1
            if k >= 0:
                st = spawns[k]
                by_t.setdefault((p, st), []).append((t, name))
                a.pickup_time[name].append(t - st)
            if name == 'shield':
                a.retreat_pickup.append(s.shields)
    for (p, st), lst in by_t.items():
        a = accs[key[p]]
        for rank, (t, name) in enumerate(sorted(lst)):
            a.pickup_order[name].append(rank + 1)


def analyse_sight(path, pilots, accs):
    """Flares (at doors: opening the way, or not going through: a noise, a look) and firing at a foe out of sight
    (where they were last seen, or where they'd have gone). Needs a dump with the seen bits and F lines."""
    names = {}
    meta = os.path.splitext(path)[0] + '.json'
    if os.path.exists(meta):
        with open(meta) as fh:
            for p in json.load(fh)['players']:
                names[p['id']] = p['name']
    frames, shots_f, fl = [], {}, []
    cur_t, cur = None, None
    weap_first = {}
    with open(path) as fh:
        for line in fh:
            kind, rest = line.rstrip('\n').split(',', 1)
            if kind not in ('P', 'F', 'W'):
                continue
            a = rest.split(',')
            t = float(a[0])
            if kind == 'F':
                shots_f[int(a[1])] = (t, int(a[2]), int(a[3]), float(a[4]), int(a[5]), int(a[6]), int(a[7]), int(a[8]), int(a[9]))
                continue
            if t != cur_t:
                cur_t, cur = t, {'P': {}, 'W': []}
                frames.append((t, cur))
            if kind == 'P':
                if len(a) < 25:
                    return
                cur['P'][int(a[1])] = (int(a[2]), v(a[3:6]), v(a[6:9]), v(a[12:15]), int(a[24]))
            else:
                sig = int(a[1])
                if sig not in weap_first:
                    weap_first[sig] = (len(frames) - 1, int(a[2]), v(a[3:6]), v(a[6:9]))
    ids = sorted({p for _, fr in frames for p in fr['P']})
    want = [p for p in ids if not pilots or str(p) in pilots or names.get(p) in pilots]
    # Who fired each weapon: the ship it left (as in analyse)
    owner = {}
    for sig, (fi, wid, pos, vel) in weap_first.items():
        fr = frames[fi][1]['P']
        sp = length(vel)
        if sp < 1:
            continue
        back = mul(norm(vel), -1)
        best, bd = None, 12.0
        for p, (seg, sp_, f, sv, seen) in fr.items():
            rel = sub(sp_, pos)
            along = dot(rel, back)
            if along < -4 or along > sp * 0.12 + 6:
                continue
            off = length(sub(rel, mul(back, along)))
            if off < bd:
                best, bd = p, off
        if best is not None:
            owner[sig] = (best, fi, wid)
    times = [t for t, _ in frames]
    for p in want:
        a = accs.setdefault(names.get(p, str(p)), Acc())
        if not hasattr(a, 'flare'):
            a.flare = Counter()
            a.flare_door_dist = []
            a.flare_through_dist = []
            a.flare_decoy_dist = []
            a.flare_minutes = 0.0
            a.blind = Counter()
            a.blind_since = []
            a.blind_off_last = []
            a.blind_off_pred = []
            a.blind_off_now = []
            a.blind_kind = Counter()
            a.lost = 0
            a.lost_then_fired = 0
        a.flare_minutes += (times[-1] - times[0]) / 60 if times else 0
        # Sight of the foe, frame by frame: when last seen, where, how fast
        last_seen = {}
        seen_at = []
        for i, (t, fr) in enumerate(frames):
            me = fr['P'].get(p)
            entry = None
            if me:
                for q, (seg, pos, f, vel, seen) in fr['P'].items():
                    if q != p and me[4] & (1 << q):
                        last_seen[q] = (t, pos, vel)
                entry = dict(last_seen)
            seen_at.append(entry)
        # Lost sight of a foe (in sight a second, then not): did it fire within 2 s after, at nothing in sight?
        my_shots = sorted((fi, sig, wid) for sig, (o, fi, wid) in owner.items() if o == p)
        shot_frames = [fi for fi, sig, wid in my_shots if WEAPON.get(wid) not in ('flare', 'smart blob')]
        prev_vis = False
        for i, (t, fr) in enumerate(frames):
            me = fr['P'].get(p)
            vis = bool(me and me[4])
            if prev_vis and not vis and me:
                a.lost += 1
                j = bisect.bisect_left(shot_frames, i)
                if j < len(shot_frames) and times[shot_frames[j]] - t < 2:
                    fr2 = frames[shot_frames[j]][1]['P'].get(p)
                    if fr2 and not fr2[4]:
                        a.lost_then_fired += 1
            prev_vis = vis
        for fi, sig, wid in my_shots:
            wname = WEAPON.get(wid, str(wid))
            t, fr = frames[fi]
            me = fr['P'].get(p)
            if not me:
                continue
            seg, pos, f, vel, seen = me
            info = shots_f.get(sig)
            if wname == 'flare':
                a.flare['all'] += 1
                if not info:
                    continue
                _, _, hitwall, dist, hseg, hside, wtype, open_, beyond = info
                if seen:
                    a.flare['foe in sight'] += 1
                if wtype == 2 and not open_:
                    a.flare['at a closed door'] += 1
                    a.flare_door_dist.append(dist)
                    # Through it within 4 s (in the segment beyond, or the door's own)
                    through = False
                    for k in range(fi, len(frames)):
                        if times[k] - t > 4:
                            break
                        m2 = frames[k][1]['P'].get(p)
                        if m2 and m2[0] == beyond:
                            through = True
                            break
                    if through:
                        a.flare['door, then through it'] += 1
                        a.flare_through_dist.append(dist)
                    else:
                        a.flare['door, not through it'] += 1
                        a.flare_decoy_dist.append(dist)
                elif wtype == 2:
                    a.flare['at an open door'] += 1
                else:
                    a.flare['at a wall'] += 1
                continue
            if wname in ('smart blob',):
                continue
            a.blind['shots'] += 1
            if seen:
                continue
            ls = seen_at[fi]
            if not ls:
                continue
            # The foe last seen most recently
            q, (lt, lpos, lvel) = max(ls.items(), key=lambda kv: kv[1][0])
            since = t - lt
            if since > 5:
                a.blind['out of sight 5s+'] += 1
                continue
            a.blind['blind'] += 1
            a.blind_kind[wname] += 1
            a.blind_since.append(since)
            shot_dir = norm(f)
            a.blind_off_last.append(angle(shot_dir, sub(lpos, pos)))
            a.blind_off_pred.append(angle(shot_dir, sub(add(lpos, mul(lvel, min(since, 1.0))), pos)))
            now_q = fr['P'].get(q)
            if now_q:
                a.blind_off_now.append(angle(shot_dir, sub(now_q[1], pos)))


def report(accs, speeds):
    out = {'weapon_speed': {w: round(statistics.median(x), 1) for w, x in speeds.items() if len(x) > 20}}
    for name, a in accs.items():
        r = {}
        r['seconds'] = round(a.seconds)
        r['kills'], r['deaths'] = a.kills, a.deaths
        r['speed'] = summary(a.speed)
        r['turn_deg_per_s'] = summary(a.turn)
        r['turn_deg_per_s_p90'] = round(pct(a.turn, .9), 1) if a.turn else None
        r['engage_distance'] = summary(a.engage_dist)
        r['closing_speed'] = summary(a.closing)
        r['fire_distance'] = {w: summary(x) for w, x in a.fire_dist.items() if len(x) >= 5}
        r['firing_lateral_speed'] = summary(a.fire_lateral)
        if a.fire_n:
            r['firing_strafe_input'] = round(a.fire_strafe_input / a.fire_n, 3)
            r['firing_forward_input'] = round(a.fire_forward_input / a.fire_n, 3)
            r['firing_back_input'] = round(a.fire_back_input / a.fire_n, 3)
        r['lead_fraction'] = summary(a.lead)
        r['aim_error_vs_lead_deg'] = summary(a.aim_err)
        r['aim_error_vs_direct_deg'] = summary(a.aim_err_direct)
        r['weapon_by_range'] = {b: dict(c.most_common()) for b, c in sorted(a.weapon_range.items())}
        r['away_speed_by_shields'] = {b: summary(x) for b, x in sorted(a.shield_radial.items())}
        r['dodge_lateral_under_threat'] = summary(a.dodge_threat)
        r['lateral_no_threat'] = summary(a.dodge_calm)
        r['pickups'] = dict(a.pickups.most_common())
        r['pickup_order'] = {k: round(statistics.mean(x), 2) for k, x in sorted(a.pickup_order.items(), key=lambda kv: statistics.mean(kv[1])) if len(x) >= 3}
        r['pickup_seconds_after_spawn'] = {k: round(statistics.median(x), 1) for k, x in a.pickup_time.items() if len(x) >= 3}
        r['shields_when_taking_shield'] = summary(a.retreat_pickup)
        if hasattr(a, 'flare'):
            r['flares'] = dict(a.flare)
            r['flares_per_minute'] = round(a.flare['all'] / a.flare_minutes, 2) if a.flare_minutes else None
            r['flare_door_distance'] = summary(a.flare_door_dist)
            r['flare_door_through_distance'] = summary(a.flare_through_dist)
            r['flare_door_not_through_distance'] = summary(a.flare_decoy_dist)
            r['blind_fire'] = dict(a.blind)
            r['blind_fire_by_weapon'] = dict(a.blind_kind.most_common())
            r['blind_seconds_since_seen'] = summary(a.blind_since)
            r['blind_aim_off_last_seen_deg'] = summary(a.blind_off_last)
            r['blind_aim_off_extrapolated_deg'] = summary(a.blind_off_pred)
            r['blind_aim_off_actual_deg'] = summary(a.blind_off_now)
            r['lost_sight'] = a.lost
            r['lost_sight_then_fired_blind_2s'] = a.lost_then_fired
        tops = {}
        for lvl, c in a.seg_time.items():
            tot = sum(c.values())
            tops[lvl] = [(s, round(100 * n / tot, 1)) for s, n in c.most_common(12)]
        r['top_segments_pct'] = tops
        if a.stats_shots:
            names = ['laser', 'vulcan', 'spreadfire', 'plasma', 'fusion', 'concussion', 'homing', 'proximity', 'smart', 'mega']
            r['accuracy'] = {names[i] if i < len(names) else str(i): '%d/%d' % (a.stats_hits[i], a.stats_shots[i])
                             for i in sorted(a.stats_shots) if a.stats_shots[i]}
            r['damage'] = {names[i] if i < len(names) else str(i): a.stats_dmg[i] for i in sorted(a.stats_dmg) if a.stats_dmg[i]}
        out[name] = r
    return out


def main(argv):
    out_json = None
    args = []
    i = 0
    while i < len(argv):
        if argv[i] == '--json':
            out_json = argv[i + 1]
            i += 2
            continue
        args.append(argv[i])
        i += 1
    accs, speeds = {}, defaultdict(list)
    for a in args:
        path, pilots = a, None
        if '@' in a:
            path, who = a.split('@', 1)
            pilots = set(who.split('+'))
        analyse(path, pilots, accs, speeds)
        analyse_sight(path, pilots, accs)
    out = report(accs, speeds)
    text = json.dumps(out, indent=1)
    if out_json:
        with open(out_json, 'w') as fh:
            fh.write(text)
    print(text)


if __name__ == '__main__':
    main(sys.argv[1:])
