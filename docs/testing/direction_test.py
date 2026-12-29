#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Direction test: one move against 30 steps of 1 % in each direction.

Usage: VDMOT_URL=... direction_test.py <ch> <out.json> [repetitions] [close|open]
See docs/testing/results/2026-12-04-drift.md."""
import sys,json,time; sys.path.insert(0, __import__('os').path.dirname(__file__))
from drift_test import *
ch=int(sys.argv[1]); out=sys.argv[2]; reps=int(sys.argv[3]) if len(sys.argv)>3 else 1; log=[]
endstop=sys.argv[4] if len(sys.argv)>4 else "close"
def ref(tag):
    r,b=reference(ch,endstop); d=r['pulses']-r['target_pulses']; log.append({"step":tag,"drift":d,"runs":[r,b]})
    print(f"{time.strftime('%H:%M:%S')} {tag:24} drift {d:+5} (ref {r['pulses']}/{r['target_pulses']} {r['ms']} ms, back {b['pulses']})",flush=True)
def steps(d,n):
    runs=[]
    for _ in range(n):
        assert valvetest(ch,action="step",delta=d); runs+=recent_moves(ch,1)
    log.append({"step":f"steps {d}x{n}","runs":runs})
try:
    post("/api/valvetest",action="start",ch=ch); time.sleep(1)
    for rep in range(1,reps+1):
        valvetest(ch,action="goto",pos=30); ref(f"set T=30 #{rep}")
        valvetest(ch,action="goto",pos=60); ref(f"A 30->60 one open #{rep}")
        valvetest(ch,action="goto",pos=30); ref(f"set T=30 #{rep}b")
        steps(10,30); ref(f"B 30->60 30 opens #{rep}")
        valvetest(ch,action="goto",pos=80); ref(f"set T=80 #{rep}")
        valvetest(ch,action="goto",pos=50); ref(f"C 80->50 one close #{rep}")
        valvetest(ch,action="goto",pos=80); ref(f"set T=80 #{rep}b")
        steps(-10,30); ref(f"D 80->50 30 closes #{rep}")
finally:
    post("/api/valvetest",action="end"); print("valve test ended",flush=True)
    json.dump({"ch":ch,"endstop":endstop,"steps":log},open(out,"w"),indent=1)
