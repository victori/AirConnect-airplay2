#!/usr/bin/env python3
"""Acoustic group-synchronization analyzer for AirPlay 2 bridged speakers.

Accepts one WAV channel per speaker captured on the same ADC clock plus the
known click-marker schedule, detects each onset, and reports per-speaker
onset offsets against a reference channel.

Onset rule (documented per plan): for each scheduled marker the analyzer
searches a window of +/- window around the expected sample, takes the peak
|sample| in the window as the marker peak, and reports the first sample
whose |value| reaches onset-frac of that peak. A marker is *missing* when
its peak is below 5% of the channel's median peak; *clipped* when any
|sample| in the window reaches the clip threshold. Missing or clipped
markers make the run inconclusive (or failed above 10% missing); they are
never silently omitted from the percentiles.

offset_ms = (speaker_onset_sample - reference_onset_sample) * 1000 / rate,
minus the propagation-time difference between speaker and reference
microphone distances (speed of sound 343 m/s) when distances are given.

Requires numpy. Run `--self-test` to check this script itself against a
synthetic capture with a known 10 ms offset and 1 ms/min drift.
"""

import argparse
import array
import csv
import math
import os
import sys
import wave

SOUND_SPEED_M_S = 343.0


def read_channel(path):
    with wave.open(path, "rb") as w:
        rate = w.getframerate()
        nch = w.getnchannels()
        data = array.array("h")
        data.frombytes(w.readframes(w.getnframes()))
    return rate, nch, data


def channel_samples(data, nch, ch):
    return data[ch::nch]


def detect_onsets(samples, rate, start_s, interval_s, count, window_s,
                  onset_frac, clip_level):
    """Return (onsets, missing, clipped) lists of marker indices."""
    half = int(window_s * rate)
    peaks, onsets, missing, clipped = [], [], [], []
    for k in range(count):
        center = int((start_s + k * interval_s) * rate)
        lo, hi = max(0, center - half), min(len(samples), center + half)
        win = samples[lo:hi]
        peak = max((abs(x) for x in win), default=0)
        peaks.append(peak)
    median_peak = sorted(peaks)[len(peaks) // 2] if peaks else 0
    for k, peak in enumerate(peaks):
        if median_peak == 0 or peak < 0.05 * median_peak:
            missing.append(k)
            onsets.append(None)
            continue
        center = int((start_s + k * interval_s) * rate)
        lo, hi = max(0, center - half), min(len(samples), center + half)
        win = samples[lo:hi]
        if any(abs(x) >= clip_level for x in win):
            clipped.append(k)
        thresh = onset_frac * peak
        onset = None
        for i, x in enumerate(win):
            if abs(x) >= thresh:
                onset = lo + i
                break
        onsets.append(onset)
    return onsets, missing, clipped


def percentile(sorted_values, p):
    if not sorted_values:
        return None
    idx = min(len(sorted_values) - 1, int(math.ceil(p / 100.0 * len(sorted_values))) - 1)
    return sorted_values[max(0, idx)]


def drift_slope_ms_min(pairs, rate):
    """Least-squares slope in ms/min of offset over marker time."""
    n = len(pairs)
    if n < 2:
        return 0.0
    xs = [t / 60.0 for t, _ in pairs]          # minutes
    ys = [o for _, o in pairs]                 # ms
    mx = sum(xs) / n
    my = sum(ys) / n
    den = sum((x - mx) ** 2 for x in xs)
    if den == 0:
        return 0.0
    return sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / den


def analyze(args):
    speakers = {}
    for spec in args.speaker:
        name, _, path = spec.partition("=")
        speakers[name] = path
    if args.reference not in speakers:
        sys.exit("reference speaker %r not among --speaker entries" % args.reference)

    rate = None
    onsets = {}
    missing_all = {}
    clipped_all = {}
    for name, path in speakers.items():
        r, nch, data = read_channel(path)
        if rate is None:
            rate = r
        elif r != rate:
            sys.exit("capture rate mismatch: %s has %d, expected %d" % (name, r, rate))
        ch = speakers[name] = channel_samples(data, nch, args.channel)

    for name, samples in speakers.items():
        o, m, c = detect_onsets(samples, rate, args.start, args.interval,
                                args.markers, args.window, args.onset_frac,
                                int(args.clip_frac * 32768))
        onsets[name], missing_all[name], clipped_all[name] = o, m, c

    ref = onsets[args.reference]
    d_ref = args.distance.get(args.reference, 0.0)
    rows = []
    per_speaker = {}
    per_speaker_pairs = {}
    for name in speakers:
        offs = []
        pairs = []
        for k in range(args.markers):
            if onsets[name][k] is None or ref[k] is None:
                continue
            off = (onsets[name][k] - ref[k]) * 1000.0 / rate
            d = args.distance.get(name, 0.0)
            if d != d_ref:
                off -= (d - d_ref) / SOUND_SPEED_M_S * 1000.0
            offs.append(off)
            pairs.append((args.start + k * args.interval, off))
            rows.append({
                "run_id": args.run_id, "speaker_id": name,
                "model": args.model.get(name, ""), "firmware": args.firmware.get(name, ""),
                "session_generation": args.generation, "marker_index": k,
                "source_presentation_ns": int((args.start + k * args.interval) * 1e9),
                "bridge_receive_ns": "", "http_send_ns": "", "estimated_render_ns": "",
                "measured_acoustic_ns": int(onsets[name][k] * 1e9 / rate),
                "uncertainty_ns": int(1e9 / rate),
            })
        per_speaker[name] = offs
        per_speaker_pairs[name] = pairs

    if args.csv:
        with open(args.csv, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=list(rows[0].keys()) if rows else ["run_id"])
            w.writeheader()
            w.writerows(rows)

    total_missing = sum(len(v) for v in missing_all.values())
    total_clipped = sum(len(v) for v in clipped_all.values())
    total = args.markers * len(speakers)

    print("run %s: %d markers x %d speakers" % (args.run_id, args.markers, len(speakers)))
    verdict = "PASS"
    slopes = {}
    for name in speakers:
        offs = per_speaker[name]
        if not offs:
            print("  %-16s NO MARKERS" % name)
            verdict = "FAILED"
            continue
        a = sorted(abs(o) for o in offs)
        slopes[name] = drift_slope_ms_min(per_speaker_pairs[name], rate)
        print("  %-16s n=%3d median=%.2fms p95=%.2fms p99=%.2fms max=%.2fms drift=%.3f ms/min"
              % (name, len(a), percentile(a, 50), percentile(a, 95),
                 percentile(a, 99), a[-1], slopes[name]))
    if total_missing:
        print("  missing markers: %d/%d" % (total_missing, total))
        verdict = "FAILED" if total_missing * 10 >= total else "INCONCLUSIVE"
    if total_clipped:
        print("  clipped markers: %d/%d" % (total_clipped, total))
        if verdict == "PASS":
            verdict = "INCONCLUSIVE"

    worst_p95 = max((percentile(sorted(abs(o) for o in v), 95) or 0)
                    for v in per_speaker.values())
    worst_p99 = max((percentile(sorted(abs(o) for o in v), 99) or 0)
                    for v in per_speaker.values())
    if worst_p95 > args.p95_ms or worst_p99 > args.p99_ms:
        verdict = "FAILED"
    worst_slope = max((abs(s) for s in slopes.values()), default=0.0)
    if worst_slope > args.max_slope:
        verdict = "FAILED"
    print("VERDICT: %s" % verdict)
    return verdict, per_speaker, worst_slope


def self_test():
    """Synthetic capture: 30 clicks, speaker B +10 ms fixed + 1 ms/min drift."""
    try:
        import numpy as np
    except ImportError:
        sys.exit("self-test requires numpy")
    rate = 48000
    secs = 60
    n = rate * secs
    t = np.arange(n) / rate
    def clicks():
        sig = np.zeros(n)
        for k in range(30):
            c = int((1.0 + 2.0 * k) * rate)
            m = np.arange(int(0.02 * rate))
            sig[c:c + len(m)] += 20000 * np.exp(-m / (0.002 * rate)) * np.sin(2 * np.pi * 1000 * m / rate)
        return sig
    rng = np.random.default_rng(7)
    ref = clicks() + rng.normal(0, 30, n)
    spk = np.zeros(n)
    # one click per speaker: B shifted +10 ms plus 1 ms/min growing delay
    for k in range(30):
        ts = 1.0 + 2.0 * k
        c = int((ts + 0.010 + ts / 60.0 * 0.001) * rate)
        m = np.arange(int(0.02 * rate))
        spk[c:c + len(m)] += 20000 * np.exp(-m / (0.002 * rate)) * np.sin(2 * np.pi * 1000 * m / rate)
    spk += rng.normal(0, 30, n)
    here = os.path.dirname(os.path.abspath(__file__))
    paths = {}
    for name, sig in (("A", ref), ("B", spk)):
        paths[name] = os.path.join(here, "fixture_%s.wav" % name)
        with wave.open(paths[name], "wb") as w:
            w.setnchannels(1)
            w.setsampwidth(2)
            w.setframerate(rate)
            w.writeframes(np.clip(sig, -32768, 32767).astype(np.int16).tobytes())

    class A:
        speaker = ["A=%s" % paths["A"], "B=%s" % paths["B"]]
        reference = "A"
        channel = 0
        start, interval, markers = 1.0, 2.0, 30
        window, onset_frac, clip_frac = 0.25, 0.3, 0.99
        distance = {}
        run_id, generation = "selftest", ""
        model = firmware = {}
        csv = None
        p95_ms, p99_ms, max_slope = 20.0, 50.0, 1.5
    verdict, per_speaker, slope = analyze(A())
    offs = per_speaker["B"]
    med = sorted(abs(o) for o in offs)[len(offs) // 2]
    ok = (verdict == "PASS" and abs(med - 10.0) <= 1.0 and abs(slope - 1.0) <= 0.5)
    for p in paths.values():
        os.remove(p)
    print("self-test: %s (median %.2f ms expect ~10, slope %.2f expect ~1)"
          % ("ok" if ok else "FAILED", med, slope))
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--speaker", action="append", default=[],
                    metavar="NAME=WAV", help="one per speaker (same ADC clock)")
    ap.add_argument("--reference", help="speaker name used as reference")
    ap.add_argument("--channel", type=int, default=0,
                    help="channel index within each WAV (default 0)")
    ap.add_argument("--start", type=float, help="first marker time (s)")
    ap.add_argument("--interval", type=float, help="marker interval (s)")
    ap.add_argument("--markers", type=int, help="number of markers")
    ap.add_argument("--window", type=float, default=0.25, help="search window +/- s")
    ap.add_argument("--onset-frac", type=float, default=0.3,
                    help="onset threshold as fraction of marker peak")
    ap.add_argument("--clip-frac", type=float, default=0.99)
    ap.add_argument("--distance", action="append", default=[],
                    metavar="NAME=M", help="mic distance in meters")
    ap.add_argument("--run-id", default="run")
    ap.add_argument("--generation", default="")
    ap.add_argument("--model", action="append", default=[], metavar="NAME=MODEL")
    ap.add_argument("--firmware", action="append", default=[], metavar="NAME=VER")
    ap.add_argument("--csv", help="write event CSV here")
    ap.add_argument("--p95-ms", type=float, default=20.0)
    ap.add_argument("--p99-ms", type=float, default=50.0)
    ap.add_argument("--max-slope", type=float, default=1.0, help="ms/min")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()

    if args.self_test:
        sys.exit(self_test())

    for req in ("speaker", "reference", "start", "interval", "markers"):
        if not getattr(args, req):
            ap.error("--%s is required" % req.replace("_", "-"))
    args.distance = dict((n, float(v)) for d in args.distance
                         for n, _, v in [d.partition("=")])
    args.model = dict(d.partition("=")[::2] for d in args.model)
    args.firmware = dict(d.partition("=")[::2] for d in args.firmware)
    verdict, _, _ = analyze(args)
    sys.exit(0 if verdict == "PASS" else 1)


if __name__ == "__main__":
    main()
