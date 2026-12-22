"""Speed numbers of one benchmark run (docs/ENGINE.md, stage 0).

Reads the log of a run made with PS2X_DRAW_STATS=1 and PS2X_MTVU_STATS=1 and prints, for the seconds given, the drawn
frames a second, the frames over 20 ms, and the VU1 thread's work per field.

    python -I tools/engine/bench_summary.py <log> [<log> ...] [--from 58] [--to 9999] [--label name]
"""
import argparse
import re
import statistics

DRAWS = re.compile(r"\[draws\] t=([\d.]+) ([\d.]+) frames/s, worst ([\d.]+) ms, over 20 ms (\d+)")
MTVU = re.compile(r"\[mtvu\] field \d+: ([\d.]+) fields/s, VU busy (\d+)%, ([\d.]+) ms VU work per field, ([\d.]+) M VU cycles")


def summarize(paths, start, end):
    frames, worst, late, fields, work, cycles = [], [], [], [], [], []
    for path in paths:
        inside = False
        with open(path, errors="replace") as f:
            for line in f:
                m = DRAWS.search(line)
                if m:
                    inside = start <= float(m.group(1)) <= end
                    if inside:
                        frames.append(float(m.group(2)))
                        worst.append(float(m.group(3)))
                        late.append(int(m.group(4)))
                    continue
                m = MTVU.search(line)
                if m and inside:  # the VU line belongs with the draws line just before it
                    fields.append(float(m.group(1)))
                    work.append(float(m.group(3)))
                    cycles.append(float(m.group(4)))
    if not frames:
        return None
    return {"samples": len(frames), "fps_median": statistics.median(frames), "fps_low": min(frames),
            "worst_ms": max(worst), "late_per_2s": statistics.mean(late),
            "fields": statistics.median(fields) if fields else 0.0, "vu_ms": statistics.median(work) if work else 0.0,
            "vu_mcycles": statistics.median(cycles) if cycles else 0.0}


def self_check():
    import os
    import tempfile
    path = os.path.join(tempfile.mkdtemp(), "log")
    with open(path, "w") as f:
        f.write("[draws] t=10.0 30.0 frames/s, worst 50.0 ms, over 20 ms 60, over 34 ms 1\n"
                "[draws] t=60.0 59.0 frames/s, worst 21.0 ms, over 20 ms 3, over 34 ms 0\n"
                "[mtvu] field 1: 59.9 fields/s, VU busy 70%, 12.00 ms VU work per field, 2.50 M VU cycles per field\n"
                "[draws] t=62.0 61.0 frames/s, worst 19.0 ms, over 20 ms 1, over 34 ms 0\n")
    r = summarize([path], 58, 9999)
    assert r["samples"] == 2 and r["fps_median"] == 60.0 and r["fps_low"] == 59.0 and r["late_per_2s"] == 2 and r["vu_ms"] == 12.0, r
    print("self-check passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("logs", nargs="*")
    parser.add_argument("--from", dest="start", type=float, default=58.0)
    parser.add_argument("--to", dest="end", type=float, default=9999.0)
    parser.add_argument("--label", default="run")
    parser.add_argument("--self-check", action="store_true")
    args = parser.parse_args()
    if args.self_check:
        return self_check()
    r = summarize(args.logs, args.start, args.end)
    if not r:
        raise SystemExit("no [draws] lines in that range: was the run made with PS2X_DRAW_STATS=1?")
    print(f"{args.label}: drawn FPS median {r['fps_median']:.1f} (lowest {r['fps_low']:.1f}), worst frame {r['worst_ms']:.0f} ms, "
          f"{r['late_per_2s']:.0f} frames over 20 ms per 2 s; updates {r['fields']:.1f}/s; VU1 work {r['vu_ms']:.1f} ms per update "
          f"({r['vu_mcycles']:.2f} M cycles); {r['samples']} samples")


if __name__ == "__main__":
    main()
