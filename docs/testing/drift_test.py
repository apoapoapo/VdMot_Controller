#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Drift test of the position tracking through the web API of the ESP32.

Runs on one valve at a time, inside a valve test that is always ended:

    VDMOT_URL=https://vdmot-eg.example drift_test.py --ch 1 --at 50 \
        --pattern baseline:3 --pattern 10:30 --pattern 50:10 --out results/

A pattern is `<delta in 0.1 %>:<cycles>` (one cycle = step +delta, step
-delta) or `baseline:<n>` (n reference runs without moves in between).
A reference run to the closing endstop comes before the first and after
every pattern; its drift is printed and all motor runs are written to
`<out>/moves.json`. `--capture` records every reference run as CSV.
See docs/testing/remote-test-session.md.
"""
import argparse
import json
import os
import ssl
import sys
import time
import urllib.parse
import urllib.request

BASE = os.environ.get("VDMOT_URL", "").rstrip("/")
CTX = ssl._create_unverified_context()
MOVING = {4, 5, 6, 7}  # opening, closing, calibrating, queued
FIELDS = ("job", "open", "end", "from", "to", "target", "target_pulses", "pulses", "coast",
          "ms", "mean_ma10", "rejected", "inserted", "resync", "pattern", "iv_mean",
          "iv_short", "iv_long", "settle", "tail", "hist")


def get(path):
    with urllib.request.urlopen(BASE + path, timeout=15, context=CTX) as r:
        return json.load(r)


def get_raw(path):
    with urllib.request.urlopen(BASE + path, timeout=30, context=CTX) as r:
        return r.read()


def post(path, **kw):
    data = urllib.parse.urlencode(kw).encode()
    req = urllib.request.Request(BASE + path, data=data)
    with urllib.request.urlopen(req, timeout=15, context=CTX) as r:
        res = json.load(r)
    if not res.get("ok"):
        raise RuntimeError(f"{path} {kw}: {res}")
    return res


def valve(st, ch):
    return next(v for v in st["valves"] if v["ch"] == ch)


def wait_idle(ch, seq_before, timeout=60, runs=1):
    """Wait until move_seq advanced by `runs` and the valve stands still.

    Returns False if no run happened within 5 s (the STM32 skips moves
    below its minimum step)."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        time.sleep(0.4)
        st = get("/api/state")
        v = valve(st, ch)
        done = (st["move_seq"] - seq_before) % 65536 >= runs
        if v["mode"] not in MOVING and done:
            time.sleep(0.3)
            if valve(get("/api/state"), ch)["mode"] not in MOVING:
                return True
        if not done and v["mode"] not in MOVING and time.time() - t0 > 5:
            return False
    raise TimeoutError(f"ch {ch} still moving after {timeout} s")


def seq():
    return get("/api/state")["move_seq"]


def valvetest(ch, **kw):
    s = seq()
    post("/api/valvetest", **kw)
    return wait_idle(ch, s)


def recent_moves(ch, n):
    m = sorted(get(f"/api/moves?ch={ch}")["moves"], key=lambda x: x["age_s"])[:n]
    return [{k: x.get(k) for k in FIELDS} for x in reversed(m)]


def reference(ch, endstop, capture_path=None):
    if capture_path:
        post("/api/capture", ch=ch)
        time.sleep(0.5)
    s = seq()
    post("/api/reference", ch=ch, endstop=endstop)
    wait_idle(ch, s, timeout=120, runs=2)  # reference run and return to the target
    if capture_path:
        t0 = time.time()
        while True:
            c = get("/api/state")["capture"]
            if c["state"] == "done" and c.get("ready") and not c.get("fetching"):
                break
            if time.time() - t0 > 60:
                raise TimeoutError(f"capture not ready: {c}")
            time.sleep(1)
        with open(capture_path, "wb") as f:
            f.write(get_raw("/api/capture.csv"))
    ref, back = recent_moves(ch, 2)
    return ref, back


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ch", type=int, required=True, help="channel, 0-based")
    ap.add_argument("--at", type=float, default=50.0, help="working position in %%")
    ap.add_argument("--endstop", choices=("close", "open"), default="close")
    ap.add_argument("--pattern", action="append", default=[], help="delta:cycles or baseline:n")
    ap.add_argument("--capture", action="store_true", help="record the reference runs")
    ap.add_argument("--out", default=".", help="directory for moves.json and captures")
    a = ap.parse_args()
    if not BASE:
        sys.exit("set VDMOT_URL")
    os.makedirs(a.out, exist_ok=True)
    log = []

    def ref(tag):
        cap = os.path.join(a.out, f"ref_{len(log):02d}_{tag}.csv") if a.capture else None
        r, b = reference(a.ch, a.endstop, cap)
        drift = r["pulses"] - r["target_pulses"]
        log.append({"step": tag, "drift": drift, "runs": [r, b]})
        print(f"{time.strftime('%H:%M:%S')} {tag:16} reference {r['pulses']} pulses, expected "
              f"{r['target_pulses']}, drift {drift:+d} | back {b['pulses']}+{b['coast']}", flush=True)

    try:
        post("/api/valvetest", action="start", ch=a.ch)
        time.sleep(1)
        valvetest(a.ch, action="goto", pos=a.at)
        ref("start")
        for p in a.pattern:
            kind, n = p.split(":")
            n = int(n)
            if kind == "baseline":
                for i in range(n):
                    ref(f"baseline{i + 1}")
                continue
            d = int(kind)
            skipped = 0
            runs = []
            for _ in range(n):
                done = valvetest(a.ch, action="step", delta=d)
                done += valvetest(a.ch, action="step", delta=-d)
                skipped += 2 - done
                # /api/moves keeps only the last runs, so collect per cycle
                if done:
                    runs += recent_moves(a.ch, done)
            log.append({"step": f"pattern {d}x{n}", "skipped": skipped, "runs": runs})
            ref(f"after_{d}x{n}")
    finally:
        post("/api/valvetest", action="end")
        print("valve test ended", flush=True)
        with open(os.path.join(a.out, "moves.json"), "w") as f:
            json.dump({"ch": a.ch, "at": a.at, "endstop": a.endstop, "steps": log}, f, indent=1)


if __name__ == "__main__":
    main()
