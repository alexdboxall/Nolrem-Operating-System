#!/usr/bin/env python3
"""
profanalyze.py - turns the kernel profiler's log lines (see kernel/include/prof.h) into a report.

    python3 tools/profanalyze.py boot.log                 the report
    python3 tools/profanalyze.py boot.log --timeline 80   ... and the first 80 events, in order, with the gaps between them
    python3 tools/profanalyze.py boot.log --thread 3      ... only what thread 3 did (see the thread list in the report)
    python3 tools/profanalyze.py boot.log --top 30        ... the 30 slowest individual spans (default 15)

The log can have anything else in it: only the profiler's lines (P, PT, PH, PI) are read.

What the numbers mean
    inclusive   the time from the start of a span to its end (so a page fault includes the disk reads inside it)
    self        inclusive time minus the time of the spans nested directly inside it on the same thread: what the span
                spent doing its own work (or waiting for another thread, which is not visible from here)
    The profiler prints its recorded events in batches, and that takes time (the log can be slow). The batches are
    recorded too ('dump'), and their time is taken out of the spans they happened inside, but only on the thread that
    printed them: another thread that was waiting at the time can't be corrected, so look at the 'dump' line.
"""

import argparse
import collections
import re
import sys

LINE_P = re.compile(r'^P (-?\d+) (\d+) (\d+) (-?\d+) (-?\d+)\s*$')
LINE_PT = re.compile(r'^PT (\d+) (\S+)\s*$')
LINE_PH = re.compile(r'^PH (\d+) ([0-9A-Fa-f]+)\s*$')
LINE_PI = re.compile(r'^PI (-?\d+) (-?\d+) (-?\d+) (-?\d+) (-?\d+) (-?\d+)\s*$')

WRAP = 1 << 31          # event times are 31 bits


def u32(v):
    return v & 0xFFFFFFFF


def parse(path):
    tags = {}
    threads = {}
    events = []             # (t_ticks, tid, tag name, a, b)
    info = None
    bad = 0
    with open(path, errors='replace') as f:
        for raw in f:
            line = raw.rstrip('\r\n')
            # Lines can be preceded by half of another thread's line.
            idx = line.rfind('P ')
            if line.startswith('P') is False and idx > 0 and LINE_P.match(line[idx:]):
                line = line[idx:]
            m = LINE_P.match(line)
            if m:
                events.append([int(m.group(1)), int(m.group(2)), int(m.group(3)), u32(int(m.group(4))), u32(int(m.group(5)))])
                continue
            m = LINE_PT.match(line)
            if m:
                tags[int(m.group(1))] = m.group(2)
                continue
            m = LINE_PH.match(line)
            if m:
                threads[int(m.group(1))] = int(m.group(2), 16)
                continue
            m = LINE_PI.match(line)
            if m:
                info = tuple(int(x) for x in m.groups())
                continue
            if line.startswith('P ') or line.startswith('PT ') or line.startswith('PI ') or line.startswith('PH '):
                bad += 1
    return tags, threads, events, info, bad


def unwrap(events):
    """Event times are 31 bits of counter and wrap; they only ever go forwards by less than half of that."""
    base = 0
    prev = None
    out = []
    for t, tid, tag, a, b in events:
        if prev is not None and t < prev - WRAP // 2:
            base += WRAP
        prev = t
        out.append((t + base, tid, tag, a, b))
    return out


class Span:
    __slots__ = ('name', 'tid', 'start', 'end', 'a', 'b', 'end_b', 'children', 'dump', 'self_ticks', 'incl_ticks')

    def __init__(self, name, tid, start, a, b):
        self.name, self.tid, self.start, self.a, self.b = name, tid, start, a, b
        self.end = None
        self.end_b = 0
        self.children = 0
        self.dump = 0


def fmt_ms(ticks, hz):
    return ticks * 1000.0 / hz


def build(events, tags):
    """Pairs up name+ / name- per thread. Returns spans, points, and counts of what didn't pair."""
    stacks = collections.defaultdict(list)
    spans, points = [], []
    unmatched_end = collections.Counter()
    for t, tid, tag, a, b in events:
        name = tags.get(tag, 'tag%d' % tag)
        st = stacks[tid]
        if name.endswith('+'):
            st.append(Span(name[:-1], tid, t, a, b))
        elif name.endswith('-'):
            base = name[:-1]
            # Close the innermost open span of this name (anything opened inside it and never closed is dropped).
            for i in range(len(st) - 1, -1, -1):
                if st[i].name == base:
                    sp = st[i]
                    del st[i:]
                    sp.end, sp.end_b = t, b
                    spans.append(sp)
                    break
            else:
                unmatched_end[base] += 1
        else:
            points.append((t, tid, name, a, b))
    unclosed = collections.Counter()
    for st in stacks.values():
        for sp in st:
            unclosed[sp.name] += 1
    return spans, points, unmatched_end, unclosed


def account(spans):
    """Works out each span's inclusive and self time, taking the profiler's own printing out. Spans are processed
    innermost first (by start descending within a thread), so a span's children are done before it is."""
    by_tid = collections.defaultdict(list)
    for sp in spans:
        by_tid[sp.tid].append(sp)
    for tid, lst in by_tid.items():
        dumps = sorted((s for s in lst if s.name == 'dump'), key=lambda s: s.start)
        for sp in lst:
            if sp.name == 'dump':
                sp.dump = 0
                continue
            d = 0
            for dp in dumps:
                if dp.end <= sp.start:
                    continue
                if dp.start >= sp.end:
                    break
                d += min(dp.end, sp.end) - max(dp.start, sp.start)
            sp.dump = d
        # direct children: nearest enclosing span on the same thread
        lst.sort(key=lambda s: (s.start, -(s.end - s.start)))
        stack = []
        for sp in lst:
            while stack and stack[-1].end <= sp.start:
                stack.pop()
            if stack and sp.name != 'dump':
                stack[-1].children += (sp.end - sp.start) - sp.dump
            stack.append(sp)
    for sp in spans:
        sp.incl_ticks = (sp.end - sp.start) - sp.dump if sp.name != 'dump' else (sp.end - sp.start)
        sp.self_ticks = sp.incl_ticks - sp.children


def table(rows, headers, widths):
    out = []
    out.append('  '.join(h.rjust(w) if i else h.ljust(w) for i, (h, w) in enumerate(zip(headers, widths))))
    for r in rows:
        out.append('  '.join((str(c).rjust(w) if i else str(c).ljust(w)) for i, (c, w) in enumerate(zip(r, widths))))
    return '\n'.join(out)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('log')
    ap.add_argument('--timeline', type=int, default=0, metavar='N', help='also print the first N events')
    ap.add_argument('--thread', type=int, default=None, help='only this thread (a number from the thread list)')
    ap.add_argument('--top', type=int, default=15, help='how many of the slowest spans to list')
    args = ap.parse_args()

    tags, threads, events, info, bad = parse(args.log)
    if not events:
        print('No profiler lines found (they start with "P "). Was the kernel built with KE_PROFILE=1, and did the floppy go idle '
              'or something call KeProfFlush(true) after the last event?')
        return 1
    if info is None:
        print('No "PI" header line found: assuming 1000000 ticks a second.')
        hz, dropped, total, log_calls, log_chars, log_ticks = 1000000, 0, len(events), 0, 0, 0
    else:
        hz, dropped, total, log_calls, log_chars, log_ticks = info
    events = unwrap(events)
    if args.thread is not None:
        events_all = events
        events = [e for e in events if e[1] == args.thread]

    spans, points, unmatched_end, unclosed = build(events, tags)
    account(spans)

    t0, t1 = events[0][0], events[-1][0]
    dump_ticks = sum(s.end - s.start for s in spans if s.name == 'dump')
    wall = t1 - t0
    wall_eff = wall - dump_ticks

    print('PROFILE  %s' % args.log)
    print('  events %d (recorded %d, dropped %d%s)   threads %d   counter %d ticks/s'
          % (len(events), total, dropped, ' - the buffer filled faster than it could be printed' if dropped else '',
             len(set(e[1] for e in events)), hz))
    if bad:
        print('  %d profiler line(s) were damaged (mixed with other output) and skipped' % bad)
    print('  first event to last: %.1f ms; of which %.1f ms is the profiler printing its own batches (dump), leaving %.1f ms'
          % (fmt_ms(wall, hz), fmt_ms(dump_ticks, hz), fmt_ms(wall_eff, hz)))
    print()

    # ---- the log
    log_ms = fmt_ms(log_ticks, hz)
    log_ms_excl = max(0.0, log_ms - fmt_ms(dump_ticks, hz))
    print('LOG OUTPUT (time spent inside KeLogPrintf, by everything, up to the last batch)')
    if log_calls:
        cps = log_chars / (log_ms / 1000.0) if log_ms > 0 else 0
        print('  %d calls, %d characters, %.1f ms in total; without the profiler\'s own batches about %.1f ms'
              % (log_calls, log_chars, log_ms, log_ms_excl))
        if wall_eff > 0:
            print('  that is %.0f%% of the profiled time. Speed while printing: about %d characters a second.'
                  % (100.0 * fmt_ms(log_ticks, hz) / fmt_ms(wall, hz) if wall else 0, cps))
        print('  (38400 baud is at most 3840 characters a second. If this is at about that speed, the serial port is the limit:'
              ' see KE_LOG_DIVISOR and KE_LOG_MUTE in core/log.c.)')
    else:
        print('  (no statistics in the log)')
    print()

    # ---- spans
    agg = collections.defaultdict(lambda: [0, 0, 0, 0])      # count, incl, self, max incl
    for sp in spans:
        a = agg[sp.name]
        a[0] += 1
        a[1] += sp.incl_ticks
        a[2] += sp.self_ticks
        a[3] = max(a[3], sp.incl_ticks)
    rows = []
    for name, (n, incl, selft, mx) in sorted(agg.items(), key=lambda kv: -kv[1][2]):
        rows.append((name, n, '%.1f' % fmt_ms(incl, hz), '%.1f' % fmt_ms(selft, hz),
                     '%.2f' % (fmt_ms(incl, hz) / n), '%.1f' % fmt_ms(mx, hz),
                     '%.1f%%' % (100.0 * selft / wall_eff if wall_eff > 0 and name != 'dump' else 0)))
    print('SPANS (sorted by self time; times in ms; one thread\'s time, so waiting for another thread counts as self)')
    print(table(rows, ['span', 'count', 'incl', 'self', 'mean', 'max', 'self/wall'], [12, 6, 10, 10, 8, 8, 9]))
    print()

    # ---- floppy
    def tot(name):
        return sum(s.incl_ticks for s in spans if s.name == name)

    def cnt(name):
        return sum(1 for s in spans if s.name == name)

    io_n, io_t = cnt('flp_io'), tot('flp_io')
    if io_n:
        print('FLOPPY')
        print('  %d requests; the floppy thread was busy for %.1f ms (%.0f%% of the profiled time), mean %.1f ms per request'
              % (io_n, fmt_ms(io_t, hz), 100.0 * io_t / wall_eff if wall_eff > 0 else 0, fmt_ms(io_t, hz) / io_n))
        print('    of that: %d motor spin-ups %.1f ms;  %d seeks %.1f ms;  %d transfers %.1f ms;  rest (setting up, copying) %.1f ms'
              % (cnt('flp_spin'), fmt_ms(tot('flp_spin'), hz), cnt('flp_seek'), fmt_ms(tot('flp_seek'), hz),
                 cnt('flp_xfer'), fmt_ms(tot('flp_xfer'), hz),
                 fmt_ms(io_t - tot('flp_spin') - tot('flp_seek') - tot('flp_xfer'), hz)))
        # queue time: requests are handled in order
        qs = [e for e in events if tags.get(e[2]) == 'flp_queue']
        ss = [e for e in events if tags.get(e[2]) == 'flp_start']
        waits = [fmt_ms(s[0] - q[0], hz) for q, s in zip(qs, ss) if s[0] >= q[0]]
        if waits:
            print('  time from a request being queued to the floppy thread starting it: mean %.1f ms, max %.1f ms'
                  % (sum(waits) / len(waits), max(waits)))
        idle = sum(1 for p in points if p[2] == 'flp_idle')
        print('  %d times the floppy went idle and switched its motor off (so the next request pays for a spin-up)' % idle)
        sectors = sum(sp.b for sp in spans if sp.name == 'flp_io')
        print('  %d sectors read/written (%.1f KB)' % (sectors, sectors * 0.5))
        print()

    # ---- page faults
    pf = [s for s in spans if s.name == 'pf']
    if pf:
        total_pf = sum(s.incl_ticks for s in pf)
        print('PAGE FAULTS')
        print('  %d faults, %.1f ms inclusive in total, mean %.2f ms, max %.1f ms'
              % (len(pf), fmt_ms(total_pf, hz), fmt_ms(total_pf, hz) / len(pf), fmt_ms(max(s.incl_ticks for s in pf), hz)))
        for what in ('origin', 'reloc', 'cpz', 'vgabmp', 'fatdisk'):
            n, t = cnt(what), tot(what)
            if n:
                print('    %-8s %5d spans %9.1f ms inclusive' % (what, n, fmt_ms(t, hz)))
        print()

    # ---- cache
    hits = sum(1 for p in points if p[2] == 'dc_hit')
    miss = sum(1 for p in points if p[2] == 'dc_miss')
    if hits or miss:
        print('DISK CACHE   %d hits, %d misses (cacheable reads only)' % (hits, miss))
        print()

    # ---- slowest
    top = sorted((s for s in spans if s.name != 'dump'), key=lambda s: -s.incl_ticks)[:args.top]
    if top:
        rows = []
        for s in top:
            rows.append(('%.1f' % fmt_ms(s.start - t0, hz), s.tid, s.name, '%.1f' % fmt_ms(s.incl_ticks, hz),
                         '%.1f' % fmt_ms(s.self_ticks, hz), '%X' % s.a, '%X' % s.b))
        print('SLOWEST SPANS')
        print(table(rows, ['at ms', 'thr', 'span', 'incl', 'self', 'a', 'b'], [9, 3, 12, 9, 9, 9, 9]))
        print()

    if unmatched_end or unclosed:
        print('NOT PAIRED  ends without a begin: %s;  begins without an end: %s'
              % (dict(unmatched_end) or 'none', dict(unclosed) or 'none'))
        print('  (some of these are expected at the very start and end, and where events were dropped)')
        print()

    if threads:
        print('THREADS  ' + '  '.join('%d=0x%08X' % (k, v) for k, v in sorted(threads.items())))
        print()

    if args.timeline:
        print('TIMELINE (ms from the first event; +gap since the previous event on any thread)')
        prev = events[0][0]
        for t, tid, tag, a, b in events[:args.timeline]:
            print('  %10.2f  +%8.2f  thr %-3d %-12s a=%X b=%X' % (fmt_ms(t - t0, hz), fmt_ms(t - prev, hz), tid, tags.get(tag, tag), a, b))
            prev = t
    return 0


if __name__ == '__main__':
    sys.exit(main())
