#!/usr/bin/env python3
"""analyze.py - slice a Kurono fluidity-benchmark serial log into a numeric report.

Reads the serial log(s) a `tools/fluid/run_scene.sh` boot wrote and emits, per
scene, frames/fps, work-time (render+present) percentiles, dropped frames/s vs a
target Hz, a histogram and the worst stalls with timestamps. Data sources, in
the order this script prefers them:

  [fr]      a2-trace per-frame records (kurono.gfxtrace=2): exact percentiles +
            full step attribution (in/wm/dmg/bg/win/fx/text/cur/present/kls/...)
  [ff]      this benchmark's per-frame records (kurono.fluid=...): exact
            percentiles, render/present split, frame gap
  [fstall]  a2-trace stall lines: used for attribution alongside [ff]
  [frame]   kurono.gfxstats=1 per-second aggregates: approximate only
  [gfxbench] the old cursor/drag/idle phase aggregates: approximate only

Scene windows come from `[fluid] scene=<name> start t=<ms>` / `... end t=<ms>`.
Without them (an older kernel, or `kurono.gfxbench=1` alone) the script falls
back to the `[gfxbench] <phase>:` lines, and failing that to the whole log.

usage: analyze.py LOG [LOG ...] [--hz 240] [--json OUT.json] [--report OUT.txt]
       [--quiet]

exit status: 0 ok, 2 no usable data.
"""
import argparse
import datetime
import json
import math
import re
import sys

# parsing
KV_RE = re.compile(r'([A-Za-z_][A-Za-z0-9_.]*)=([^\s,]+)')
NUM_RE = re.compile(r'^-?\d+(?:\.\d+)?$')
PREFIX_RE = re.compile(r'^\[\d+\]\s*')


def kv(line):
    out = {}
    for k, v in KV_RE.findall(line):
        if NUM_RE.match(v):
            out[k] = float(v) if '.' in v else int(v)
        else:
            out[k] = v
    return out


FRAME_RE = re.compile(
    r'frames=(\d+)\s+ms=(\d+)\s+fps=(\d+)\s+hz=(\d+)\s+'
    r'work_us avg=(\d+)\s+p50=(\d+)\s+p99=(\d+)\s+max=(\d+)\s+'
    r'render_us avg=(\d+)\s+max=(\d+)\s+present_us avg=(\d+)\s+max=(\d+)\s+'
    r'over_budget=(\d+)\s+late=(\d+)\s+gap_max_us=(\d+)')


class Scene:
    def __init__(self, name, t0):
        self.name = name
        self.t0 = t0
        self.t1 = None
        self.start = {}
        self.end = {}
        self.ff = []        # dicts: t, total, render, present, gap
        self.fr = []        # dicts: t, total, budget, steps...
        self.stall = []     # a2 [fstall]
        self.frame = []     # per-second [frame] aggregates
        self.ftrace = []    # per-second [ftrace]
        self.gfxbench = []
        self.line0 = None
        self.line1 = None

    def add_perframe(self, r):
        """[ff] or [fr] -> normalised {t, total, render, present, gap, attr}."""
        t = r.get('t')
        total = r.get('total_us', r.get('total'))
        if t is None or total is None:
            return None
        rec = {'t': int(t), 'total': int(total), 'attr': r}
        for k in ('render', 'present', 'gap'):
            if k in r:
                rec[k] = int(r[k])
        return rec


def parse_log(path, hz):
    scenes = []
    cur = None
    pending = []           # unmatched [ff]/[fr] without a scene window yet
    gfx_phases = []
    frames_seen = []
    res = None
    log_hz = None
    kernel_flags = None
    for idx, raw in enumerate(open(path, 'r', errors='replace')):
        line = PREFIX_RE.sub('', raw.rstrip('\n\r'))
        if not line:
            continue
        if kernel_flags is None and line.startswith('Boot cmdline:'):
            kernel_flags = line[len('Boot cmdline:'):].strip()
            m = re.search(r'kurono\.res=(\S+)', kernel_flags)
            if m:
                res = m.group(1)
        if '[fluid]' in line:
            if ' scene=' in line and ' start ' in line:
                r = kv(line)
                s = Scene(r.get('scene', '?'), int(r.get('t', 0)))
                s.log = path
                s.start = r
                s.line0 = idx
                scenes.append(s)
                cur = s
                if s.name in ('scroll-term', 'scroll-files') and not res:
                    res = r.get('out')
            elif ' scene=' in line and ' end ' in line:
                r = kv(line)
                tgt = None
                for s in reversed(scenes):
                    if s.name == r.get('scene') and s.t1 is None:
                        tgt = s
                        break
                if tgt is not None:
                    tgt.end = r
                    tgt.t1 = int(r.get('t', 0))
                    tgt.line1 = idx
                cur = None
            elif ' hist ' in line or ' worst ' in line or ' anim ' in line:
                pass
            continue
        if '[fr]' in line:
            r = kv(line)
            rec = {'t': int(r['t']) if 't' in r else None,
                   'total': int(r.get('total', 0)),
                   'budget': int(r.get('budget', 0)),
                   'attr': r}
            if rec['t'] is not None:
                if 'present' in r:
                    rec['present'] = int(r['present'])
                pending.append(rec)
            continue
        if '[ff]' in line:
            r = kv(line)
            if 't' in r:
                rec = {'t': int(r['t']), 'total': int(r.get('total', 0)),
                       'render': int(r.get('render', 0)),
                       'present': int(r.get('present', 0)),
                       'gap': int(r.get('gap', 0)), 'attr': r}
                pending.append(rec)
            continue
        if '[fstall]' in line:
            r = kv(line)
            if 't' in r:
                pending.append({'t': int(r['t']), 'stall': r})
            continue
        if '[ftrace]' in line:
            r = kv(line)
            if 't' in r:
                pending.append({'t': int(r['t']), 'ftrace': r})
            continue
        if '[frame]' in line:
            m = FRAME_RE.search(line)
            if m:
                v = [int(x) for x in m.groups()]
                pending.append({'frame': {
                    'frames': v[0], 'ms': v[1], 'fps': v[2], 'hz': v[3],
                    'work_avg': v[4], 'p50': v[5], 'p99': v[6], 'max': v[7],
                    'render_avg': v[8], 'render_max': v[9],
                    'present_avg': v[10], 'present_max': v[11],
                    'over': v[12], 'late': v[13], 'gap_max': v[14]}})
                if log_hz is None:
                    log_hz = v[3]
            continue
        if '[gfxbench]' in line and re.search(r'\[gfxbench\] (cursor|drag|idle): frames=', line):
            m = FRAME_RE.search(line)
            nm = re.search(r'\[gfxbench\] (cursor|drag|idle):', line)
            if m:
                v = [int(x) for x in m.groups()]
                gfx_phases.append({
                    'name': nm.group(1), 'frames': v[0], 'ms': v[1], 'fps': v[2],
                    'hz': v[3], 'work_avg': v[4], 'p50': v[5], 'p99': v[6],
                    'max': v[7], 'render_avg': v[8], 'present_avg': v[10],
                    'over': v[12], 'late': v[13], 'gap_max': v[14],
                    'line': idx})
            continue

    # distribute the pending per-frame lines into the scene windows (by t). A
    # line before the first start marker is dropped; a line after an end marker
    # belongs to the scene that just ended if t <= its end.
    for rec in pending:
        t = rec.get('t')
        if t is None:
            continue
        owner = None
        for s in scenes:
            if s.t1 is None:
                continue
            if s.t0 <= t <= s.t1:
                owner = s
                break
        if owner is None and 'frame' in rec and scenes:
            owner = scenes[-1]
        if owner is None:
            continue
        if 'stall' in rec:
            owner.stall.append(rec['stall'])
        elif 'ftrace' in rec:
            owner.ftrace.append(rec['ftrace'])
        elif 'frame' in rec:
            owner.frame.append(rec['frame'])
        elif 'render' in rec:
            owner.ff.append(rec)
        else:
            owner.fr.append(rec)

    # [gfxbench] lines have no t=: attach by log line index when fluid windows
    # exist, so an oracle/gfxbench run can share a log with the scenes.
    for g in gfx_phases:
        owner = None
        for s in scenes:
            if s.line0 is not None and s.line1 is not None and s.line0 < g['line'] < s.line1:
                owner = s
                break
        if owner is not None:
            owner.gfxbench.append(g)

    if not scenes:
        if gfx_phases:
            return {'scenes': [], 'gfxbench': gfx_phases, 'res': res,
                    'log_hz': log_hz, 'cmdline': kernel_flags}
        # last resort: the whole log is one scene, from the first timestamped
        # per-frame line to the last.
        if pending:
            ts = [r['t'] for r in pending if r.get('t') is not None]
            s = Scene('all', min(ts))
            s.log = path
            s.t1 = max(ts)
            for rec in pending:
                if rec.get('t') is None and 'frame' in rec:
                    s.frame.append(rec['frame'])
                elif rec.get('t') is None:
                    continue
                elif 'stall' in rec:
                    s.stall.append(rec['stall'])
                elif 'ftrace' in rec:
                    s.ftrace.append(rec['ftrace'])
                elif 'frame' in rec:
                    s.frame.append(rec['frame'])
                elif 'render' in rec:
                    s.ff.append(rec)
                else:
                    s.fr.append(rec)
            scenes = [s]
        elif frames_seen:
            return {'scenes': [], 'gfxbench': [], 'res': res, 'log_hz': log_hz,
                    'cmdline': kernel_flags}
        else:
            return None
    return {'scenes': scenes, 'gfxbench': [], 'res': res,
            'log_hz': log_hz, 'cmdline': kernel_flags}


# statistics
def pct(values, p):
    if not values:
        return None
    vs = sorted(values)
    # nearest-rank
    k = max(1, int(math.ceil(p / 100.0 * len(vs))))
    return vs[min(k, len(vs)) - 1]


def hist(values, bucket=100, max_us=20000):
    nb = max_us // bucket
    bins = [0] * (nb + 1)
    for v in values:
        i = min(v // bucket, nb)
        bins[i] += 1
    return bins


def find_stall(stalls, t, tol=7):
    best = None
    for s in stalls:
        if 't' not in s:
            continue
        d = abs(int(s['t']) - t)
        if d <= tol and (best is None or d < abs(int(best['t']) - t)):
            best = s
    return best


STEP_KEYS = ('in', 'wm', 'dmg', 'bg', 'win', 'fx', 'text', 'cur', 'present',
             'kls', 'desched', 'allocs', 'dmgpx', 'lat_in_us', 'bytes', 'tmiss',
             'full', 'late')


def attribution(rec):
    a = rec.get('attr') or {}
    out = {}
    for k in STEP_KEYS:
        if k in a:
            out[k] = a[k]
    return out


def analyse_scene(s, hz):  # noqa: C901
    period_us = 1e6 / hz if hz else 0
    res = {
        'name': s.name,
        't_start_ms': s.t0,
        't_end_ms': s.t1,
        'duration_ms': (s.t1 - s.t0) if (s.t1 is not None and s.t0 is not None) else None,
        'hz_target': hz,
        'pacer_hz_start': s.start.get('hz'),
        'pacer_hz_end': s.end.get('end_hz'),
        'resolution': s.start.get('out'),
        'source': None,
        'frames': 0,
        'fps': None,
        'work_ms': {},
        'render_ms_avg': None,
        'present_ms_avg': None,
        'budget_us': s.start.get('budget_us'),
        'over_budget_frames': None,
        'over_budget_per_s': None,
        'dropped_per_s': None,
        'dropped_frames': None,
        'gap_ms': {},
        'histogram_ms': None,
        'worst_work': [],
        'worst_gap': [],
        'ftrace': [],
        'gfxbench': s.gfxbench,
        'meta': {'start': s.start, 'end': s.end},
        'notes': [],
    }

    fr = s.fr
    ff = s.ff
    if fr:
        recs = sorted(fr, key=lambda r: r['t'])
        res['source'] = 'fr'
    elif ff:
        recs = sorted(ff, key=lambda r: r['t'])
        res['source'] = 'ff'
    else:
        recs = []

    if recs:
        works = [r['total'] for r in recs]
        gaps = []
        for a, b in zip(recs, recs[1:]):
            d = (b['t'] - a['t']) * 1000
            gaps.append(max(0, d))
        n = len(works)
        span_ms = (recs[-1]['t'] - recs[0]['t']) if n > 1 else 0
        if res['duration_ms']:
            span_ms = res['duration_ms']
        res['frames'] = n
        res['fps'] = round(n * 1000.0 / span_ms, 2) if span_ms else None
        res['work_ms'] = {
            'p50': round(pct(works, 50) / 1000.0, 3),
            'p90': round(pct(works, 90) / 1000.0, 3),
            'p99': round(pct(works, 99) / 1000.0, 3),
            'p99.9': round(pct(works, 99.9) / 1000.0, 3),
            'max': round(max(works) / 1000.0, 3),
            'mean': round(sum(works) / n / 1000.0, 3),
        }
        if 'render' in recs[0]:
            res['render_ms_avg'] = round(sum(r.get('render', 0) for r in recs) / n / 1000.0, 3)
            res['present_ms_avg'] = round(sum(r.get('present', 0) for r in recs) / n / 1000.0, 3)
        elif 'present' in recs[0]:
            res['present_ms_avg'] = round(sum(r.get('present', 0) for r in recs) / n / 1000.0, 3)
        if period_us:
            over = sum(1 for w in works if w > period_us)
            res['over_budget_frames'] = over
            res['over_budget_per_s'] = round(over * 1000.0 / span_ms, 2) if span_ms else None
            dropped = 0
            for g in gaps:
                slots = int(round(g / period_us))
                if slots > 1:
                    dropped += slots - 1
            res['dropped_frames'] = dropped
            res['dropped_per_s'] = round(dropped * 1000.0 / span_ms, 2) if span_ms else None
        gv = sorted(gaps)
        if gv:
            res['gap_ms'] = {
                'p50': round(pct(gv, 50) / 1000.0, 3),
                'p99': round(pct(gv, 99) / 1000.0, 3),
                'max': round(max(gv) / 1000.0, 3),
            }
        bins = hist(works)
        res['histogram_ms'] = {
            'bucket_ms': 0.1,
            'counts': bins,
            'overflow_from_ms': 20.0,
        }
        # the 10 worst frames by work, with a2-trace attribution when present
        for r in sorted(recs, key=lambda r: -r['total'])[:10]:
            st = find_stall(s.stall, r['t']) or {}
            res['worst_work'].append({
                't_ms': r['t'],
                'work_ms': round(r['total'] / 1000.0, 3),
                'render_ms': round(r['render'] / 1000.0, 3) if 'render' in r else None,
                'present_ms': round(r['present'] / 1000.0, 3) if 'present' in r else None,
                'gap_ms': round(r['gap'] / 1000.0, 3) if 'gap' in r else None,
                'attr': attribution(r) or {k: st[k] for k in STEP_KEYS if k in st},
            })
        by_gap = sorted(((g, i) for i, g in enumerate(gaps)), reverse=True)[:10]
        for g, i in by_gap:
            r = recs[i + 1]
            st = find_stall(s.stall, r['t']) or {}
            res['worst_gap'].append({
                't_ms': r['t'],
                'gap_ms': round(g / 1000.0, 3),
                'work_ms': round(r['total'] / 1000.0, 3),
                'attr': attribution(r) or {k: st[k] for k in STEP_KEYS if k in st},
            })
    elif s.frame:
        # per-second [frame] aggregates: fps and max/mean are exact, the
        # percentiles are the worst per-second values seen (an upper bound).
        fr_ = s.frame
        frames = sum(f['frames'] for f in fr_)
        ms = sum(f['ms'] for f in fr_)
        res['source'] = 'frame'
        res['frames'] = frames
        res['fps'] = round(frames * 1000.0 / ms, 2) if ms else None
        res['work_ms'] = {
            'p50': round(max(f['p50'] for f in fr_) / 1000.0, 3),
            'p90': None,
            'p99': round(max(f['p99'] for f in fr_) / 1000.0, 3),
            'p99.9': None,
            'max': round(max(f['max'] for f in fr_) / 1000.0, 3),
            'mean': round(sum(f['work_avg'] * f['frames'] for f in fr_) / max(1, frames) / 1000.0, 3),
        }
        res['render_ms_avg'] = round(
            sum(f['render_avg'] * f['frames'] for f in fr_) / max(1, frames) / 1000.0, 3)
        res['present_ms_avg'] = round(
            sum(f['present_avg'] * f['frames'] for f in fr_) / max(1, frames) / 1000.0, 3)
        res['over_budget_frames'] = sum(f['over'] for f in fr_)
        res['over_budget_per_s'] = round(
            res['over_budget_frames'] * 1000.0 / ms, 2) if ms else None
        res['gap_ms'] = {'max': round(max(f['gap_max'] for f in fr_) / 1000.0, 3)}
        res['notes'].append('percentiles are the worst per-second values ([frame] only); '
                            'no per-frame data in this window')
    elif s.gfxbench:
        g = s.gfxbench[0]
        res['source'] = 'gfxbench'
        res['frames'] = g['frames']
        res['fps'] = g['fps']
        res['work_ms'] = {'p50': round(g['p50'] / 1000.0, 3), 'p90': None,
                          'p99': round(g['p99'] / 1000.0, 3), 'p99.9': None,
                          'max': round(g['max'] / 1000.0, 3),
                          'mean': round(g['work_avg'] / 1000.0, 3)}
        res['render_ms_avg'] = round(g['render_avg'] / 1000.0, 3)
        res['present_ms_avg'] = round(g['present_avg'] / 1000.0, 3)
        res['over_budget_frames'] = g['over']
        res['gap_ms'] = {'max': round(g['gap_max'] / 1000.0, 3)}
        res['notes'].append('aggregate only ([gfxbench] phase line): p90/p99.9 unknown')

    # per-second a2-trace summaries inside the window (kls/sched/heap attribution)
    res['ftrace'] = [{
        't_ms': int(f['t']),
        'fps': f.get('fps'),
        'p50_ms': round(f['p50'] / 1000.0, 3) if 'p50' in f else None,
        'p99_ms': round(f['p99'] / 1000.0, 3) if 'p99' in f else None,
        'max_ms': round(f['max'] / 1000.0, 3) if 'max' in f else None,
        'kls_us': f.get('kls_us'), 'sched_us': f.get('sched_us'),
        'heap': f.get('heap')} for f in s.ftrace]

    if res['budget_us'] and hz and abs(res['budget_us'] - 1e6 / hz) > 0.02 * (1e6 / hz):
        res['notes'].append('scene budget was %d us (pacer %s Hz) while the report judges '
                            'against %d Hz (%.0f us)' % (res['budget_us'],
                                                         s.start.get('hz'), hz, 1e6 / hz))
    for key in ('pacer_hz_start', 'pacer_hz_end'):
        v = res.get(key)
        if v and hz and v < 0.9 * hz:
            res['notes'].append('%s %s Hz (below the %g Hz target): dropped/s counts the '
                                'pacer cadence as well as real stalls' % (key, v, hz))
            break
    return res


# output
def reason_text(ms):
    return '%.2f' % ms if ms is not None else '-'


def text_report(report):
    L = []
    L.append('Kurono fluidity benchmark report  (%s)' % report['generated'])
    for log in report['logs']:
        L.append('  log: %s' % log)
    if report.get('resolution'):
        L.append('  resolution: %s' % report['resolution'])
    if report.get('cmdline'):
        L.append('  cmdline: %s' % report['cmdline'])
    L.append('  target: %g Hz (%.2f ms budget)   core metric: work_ms = render+present'
             % (report['hz'], 1000.0 / report['hz']))
    L.append('')
    rows = report['scenes']
    if not rows:
        L.append('no [fluid] scenes, [gfxbench] phases or [frame] windows found in the log')
        return '\n'.join(L)
    hdr = ('%-34s %6s %7s %8s %8s %8s %8s %8s %8s %8s %7s' %
           ('scene', 'frames', 'fps', 'w_mean', 'w_p50', 'w_p90', 'w_p99',
            'w_p99.9', 'w_max', 'gap_max', 'drop/s'))
    L.append(hdr)
    L.append('-' * len(hdr))
    for r in rows:
        w = r['work_ms'] or {}
        label = r.get('label', r['name'])
        if len(label) > 34:
            label = label[:31] + '...'
        L.append('%-34s %6d %7s %8s %8s %8s %8s %8s %8s %8s %7s' % (
            label, r['frames'],
            ('%.1f' % r['fps']) if r['fps'] is not None else '-',
            reason_text(w.get('mean')), reason_text(w.get('p50')),
            reason_text(w.get('p90')), reason_text(w.get('p99')),
            reason_text(w.get('p99.9')), reason_text(w.get('max')),
            reason_text((r.get('gap_ms') or {}).get('max')),
            ('%.1f' % r['dropped_per_s']) if r['dropped_per_s'] is not None else '-'))
    L.append('')
    L.append('times in ms; w_* = work time per frame (render+present), the number that')
    L.append('predicts the laptop panel. drop/s counts frame intervals longer than a')
    L.append('%g Hz period (dropped slots).' % report['hz'])
    L.append('')
    for r in rows:
        L.append('== %s  (%s) ==' % (r.get('label', r['name']), r['source'] or 'no data'))
        line = ('  window %s..%s ms' % (r['t_start_ms'], r['t_end_ms'])
                if r['t_start_ms'] is not None else '  window: aggregate (no start/end marker)')
        if r['duration_ms']:
            line += ' (%d ms)' % r['duration_ms']
        if r['pacer_hz_start'] is not None:
            line += '  pacer start %s Hz' % r['pacer_hz_start']
        if r['pacer_hz_end'] is not None:
            line += ' end %s Hz' % r['pacer_hz_end']
        if r['budget_us']:
            line += '  budget %d us' % r['budget_us']
        L.append(line)
        if r['frames']:
            L.append('  frames %d  fps %s  work mean %s  render avg %s  present avg %s' % (
                r['frames'], r['fps'], reason_text((r['work_ms'] or {}).get('mean')),
                reason_text(r['render_ms_avg']), reason_text(r['present_ms_avg'])))
            if r['over_budget_frames'] is not None:
                L.append('  over %g Hz budget: %d frames (%s/s)' % (
                    report['hz'], r['over_budget_frames'],
                    ('%.1f' % r['over_budget_per_s']) if r['over_budget_per_s'] is not None else '-'))
            if r['dropped_frames'] is not None:
                L.append('  dropped vs %g Hz: %d slots (%s/s)' % (
                    report['hz'], r['dropped_frames'],
                    ('%.1f' % r['dropped_per_s']) if r['dropped_per_s'] is not None else '-'))
        m = r['meta']['end'] if r.get('meta') else {}
        verify = []
        for k, label in (('dragging', 'dragging'), ('reps', 'reps'),
                         ('wheels', 'wheels'), ('client', 'client'),
                         ('windows', 'windows'), ('drags', 'drags'),
                         ('cmds', 'cmds'), ('cycles', 'cycles'),
                         ('ops', 'ops')):
            if k in m:
                verify.append('%s=%s' % (label, m[k]))
        if 'g0_w' in m and 'win_w' in m:
            verify.append('window %sx%s -> %sx%s' % (m.get('g0_w'), m.get('g0_h'),
                                                     m.get('win_w'), m.get('win_h')))
            if 'win_x' in m and 'win_y' in m:
                verify.append('at %s,%s' % (m.get('win_x'), m.get('win_y')))
        if verify:
            L.append('  ran: ' + '  '.join(verify))
        for n in r['notes']:
            L.append('  note: %s' % n)
        if r.get('histogram_ms'):
            h = r['histogram_ms']
            nz = ['%.1fms:%d' % (i * h['bucket_ms'], c)
                  for i, c in enumerate(h['counts']) if c]
            if nz:
                L.append('  histogram: ' + ' '.join(nz))
        if r['worst_work']:
            L.append('  worst frames by work:')
            for w in r['worst_work'][:10]:
                extra = ''
                a = w.get('attr') or {}
                if a.get('kls') or a.get('desched'):
                    extra = ' kls=%sus desched=%sus' % (a.get('kls', '?'), a.get('desched', '?'))
                L.append('    t=%-8d work=%-8.3f render=%-8s present=%-8s gap=%-7s%s' % (
                    w['t_ms'], w['work_ms'],
                    reason_text(w.get('render_ms')), reason_text(w.get('present_ms')),
                    reason_text(w.get('gap_ms')), extra))
        if r['worst_gap']:
            L.append('  worst stalls by frame gap:')
            for w in r['worst_gap'][:10]:
                a = w.get('attr') or {}
                extra = ''
                if a.get('present') is not None:
                    extra = ' present=%sus' % a['present']
                L.append('    t=%-8d gap=%-9.3f work=%-8.3f%s' % (
                    w['t_ms'], w['gap_ms'], w['work_ms'], extra))
        if r['ftrace']:
            L.append('  [ftrace] 1 s windows:')
            for f in r['ftrace'][:30]:
                L.append('    t=%-8d fps=%-5s p99=%-7s max=%-7s kls_us=%-6s sched_us=%-6s' % (
                    f['t_ms'], f['fps'], f['p99_ms'], f['max_ms'], f['kls_us'], f['sched_us']))
        L.append('')
    return '\n'.join(L)


def main(argv=None):
    ap = argparse.ArgumentParser(description='analyze a Kurono fluidity benchmark log')
    ap.add_argument('logs', nargs='+')
    ap.add_argument('--hz', type=float, default=240.0,
                    help='target refresh rate for dropped-frame accounting (default 240)')
    ap.add_argument('--json', help='write the JSON report here')
    ap.add_argument('--report', help='write the text report here')
    ap.add_argument('--quiet', action='store_true')
    args = ap.parse_args(argv)

    scenes = []
    gfx = []
    res = None
    log_hz = None
    cmdlines = []
    for path in args.logs:
        p = parse_log(path, args.hz)
        if p is None:
            print('analyze: no usable data in %s' % path, file=sys.stderr)
            continue
        if p.get('res'):
            res = res or p['res']
        if p.get('log_hz'):
            log_hz = log_hz or p['log_hz']
        if p.get('cmdline'):
            cmdlines.append(p['cmdline'])
        if p['scenes']:
            scenes.extend(p['scenes'])
        else:
            gfx.extend(p.get('gfxbench') or [])

    rows = []
    multi = len(args.logs) > 1
    tag_of = {}
    for lg in args.logs:
        base = lg.replace('\\', '/').split('/')[-1]
        if base.endswith('.log'):
            base = base[:-4]
        tag_of[lg] = base
    for s in scenes:
        r = analyse_scene(s, args.hz)
        if multi:
            r['log'] = s.log
            r['label'] = '%s@%s' % (s.name, tag_of.get(s.log, s.log))
        else:
            r['log'] = s.log
            r['label'] = s.name
        rows.append(r)
    for g in gfx:
        s = Scene(g['name'], None)
        s.log = args.logs[0] if args.logs else ''
        s.gfxbench = [g]
        r = analyse_scene(s, args.hz)
        r['source'] = 'gfxbench'
        r['log'] = s.log
        r['label'] = ('%s@%s' % (s.name, tag_of.get(s.log, s.log))) if multi else s.name
        rows.append(r)

    if not rows:
        print('analyze: nothing to report', file=sys.stderr)
        return 2

    report = {
        'generated': datetime.datetime.now().isoformat(timespec='seconds'),
        'logs': args.logs,
        'hz': args.hz,
        'resolution': res,
        'log_hz': log_hz,
        'cmdline': cmdlines[0] if cmdlines else None,
        'scenes': rows,
    }
    txt = text_report(report)
    if not args.quiet:
        print(txt)
    if args.report:
        open(args.report, 'w').write(txt + '\n')
    if args.json:
        json.dump(report, open(args.json, 'w'), indent=1)
    return 0


if __name__ == '__main__':
    sys.exit(main())
