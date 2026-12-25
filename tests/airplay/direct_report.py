"""Evaluate one standalone direct-probe log. No TV access or panel visibility claim."""
import argparse
import json
from pathlib import Path
import re


def single(pattern, log):
    matches = re.findall(pattern, log)
    if len(matches) != 1:
        raise ValueError('Need exactly one complete trial with decoder and sink counters')
    return matches[0]


def render_span(log, rendered):
    """Read either full basesink debug output or a compact first/last extract."""
    stamp = r'(\d+:\d{2}:\d{2}\.\d+)'
    summary = re.findall(r'Render times (\d+) ' + stamp + ' ' + stamp, log)
    calls = re.findall(stamp + r'[^\n]*gst_base_sink_chain_unlocked[^\n]*<display>'
                       r'[^\n]*rendering (?:object|buffer)', log)
    if not summary and not calls:
        return None
    if len(summary) > 1 or (summary and calls):
        raise ValueError('Ambiguous render timing')
    if summary:
        count, first, last = summary[0]
    else:
        count, first, last = len(calls), calls[0], calls[-1]
    if int(count) != rendered:
        raise ValueError('Render timestamp count differs from sink count')
    if rendered < 2:
        return None

    def seconds(value):
        hours, minutes, sec = value.split(':')
        return int(hours)*3600 + int(minutes)*60 + float(sec)

    elapsed = seconds(last) - seconds(first)
    if elapsed <= 0:
        raise ValueError('Non-advancing render timestamps')
    return elapsed


def report(log, expected, fps):
    codec, rate, inputs, outputs, first, span, gap = single(
        r'Probe codec=(vp9|hevc|h264) stage=decoder fps=(\d+) inputs=(\d+) outputs=(\d+) '
        r'first_us=(\d+) span_us=(\d+) max_gap_us=(\d+)', log)
    rendered, dropped = map(int, single(r'rendered:\s*(\d+),\s*dropped:\s*(\d+)', log))
    complete = int(single(r'DECODE_COMPLETE (?:buffered|preroll|display) frames=(\d+)', log))
    if fps != int(rate) or expected < 2 or fps not in (30, 60):
        raise ValueError('Unexpected input timing')
    if not (expected == complete == int(inputs) == int(outputs) == rendered + dropped):
        raise ValueError('Incomplete trial or inconsistent frame counts')
    span = int(span)
    if not span or int(gap) > span:
        raise ValueError('Invalid decoder output timing')
    # Decoder output can arrive in bursts before the sink presents it.
    # Flag a span over one frame longer than the expected first-to-last interval.
    late = span * fps > expected * 1000000
    # Preroll can stretch decoder output even while the sink keeps exact time.
    elapsed = render_span(log, rendered)
    cadence_ok = None if elapsed is None else abs(elapsed * fps - (expected - 1)) <= 1
    geometry = [dict(width=int(w), height=int(h), rate=rate_hint)
                for w,h,rate_hint in re.findall(
                    r'Sink media-info width=(\d+) height=(\d+) rate=(\d+/\d+)', log)]
    return dict(sink_media_info=geometry, codec=codec, fps=fps, outputs=expected, rendered=rendered, dropped=dropped,
                first_ms=int(first)/1000, span_ms=span/1000, max_gap_ms=int(gap)/1000,
                output_span_over_budget=late, render_cadence_ok=cadence_ok,
                render_span_ms=None if elapsed is None else round(elapsed * 1000, 3),
                render_fps=None if elapsed is None else round((rendered - 1) / elapsed, 3),
                counters_ok=not dropped and (not late if cadence_ok is None else cadence_ok),
                panel_verified=False, gst_critical=log.count('GStreamer-CRITICAL'))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('frames', type=int)
    parser.add_argument('fps', type=int, choices=(30, 60))
    args = parser.parse_args()
    try:
        result = report(args.log.read_text(errors='replace'), args.frames, args.fps)
    except ValueError as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result['counters_ok'] else 1)
