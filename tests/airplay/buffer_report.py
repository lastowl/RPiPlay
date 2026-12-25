"""Summarize the combined output of one completed buffered_tv.py --buffer-test."""
import re
import sys
from collections import defaultdict


def summarize(log):
    sections = re.split(r'^Comparing (\d+) ms requested buffer, format bit 19\s*$', log, flags=re.M)
    targets = list(map(int, sections[1::2]))
    if not targets or len(targets) % 2 or targets != targets[::-1]:
        raise ValueError('Expected one complete forward and reverse sweep of format bit 19')
    rows = defaultdict(list)
    for target, section in zip(targets, sections[2::2]):
        def metric(pattern):
            values = re.findall(pattern, section)
            if len(values) != 1:
                raise ValueError(f'Incomplete or ambiguous {target} ms result for {pattern}')
            return int(values[0])

        frames = metric(r'pulse target_frames=(\d+)')
        underruns = metric(r'underruns=(-?\d+)')
        peak = metric(r'peak reported latency (\d+) us')
        gap = metric(r'max write gap (\d+) us')
        late = metric(r'buffer comparison holds=3 late_trim=(\d+)')
        if gap < 200000:
            raise ValueError(f'Missing 200 ms interruption at {target} ms')
        rows[target].append((frames, underruns, peak, late))

    yield 'request_ms  target_ms  runs  no_trim  worst_trim_ms  peak_ms  underruns'
    for target, runs in sorted(rows.items()):
        frames, underruns, peak, late = zip(*runs)
        counts = str(sum(underruns)) if min(underruns) >= 0 else 'unknown'
        lengths = '/'.join(f'{f / 44.1:.1f}' for f in sorted(set(frames)))
        yield (f'{target:10}  {lengths:>9}  {len(runs):4}  {late.count(0):7}  '
               f'{max(late)/44.1:13.1f}  {max(peak)/1000:7.1f}  {counts:>9}')


if __name__ == '__main__':
    try:
        print(*summarize(sys.stdin.read()), sep='\n')
    except ValueError as error:
        sys.exit(str(error))
