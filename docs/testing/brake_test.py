#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Short brake test: sets brake_mode/brake_ms, captures one step each way,
10 opening and 10 closing steps of 1 % with reference runs, resets brake_mode=0.

Usage: VDMOT_URL=... brake_test.py <ch> <brake_mode> <brake_ms> <out dir>"""
import sys,json,time,os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drift_test import *
ch=int(sys.argv[1]); mode=int(sys.argv[2]); bms=int(sys.argv[3]); out=sys.argv[4]; os.makedirs(out,exist_ok=True)
log=[]
def P(*a): print(time.strftime('%H:%M:%S'),*a,flush=True)
def setmotor(**kw):
    m=dict(get("/api/state")["motor"]); m.update(kw); post("/api/config/motor",**m)
    time.sleep(1.5); P("motor params now", {k:get("/api/state")["motor"][k] for k in ("brake_mode","brake_ms")})
def ref(tag):
    r,b=reference(ch,"close"); d=r['pulses']-r['target_pulses']; log.append({"step":tag,"drift":d,"runs":[r,b]})
    P(f"{tag:22} drift {d:+5} (ref {r['pulses']}/{r['target_pulses']}, end {r['end']}, back {b['pulses']}+{b['coast']})")
def capstep(name,d):
    post("/api/capture",ch=ch); time.sleep(0.5)
    assert valvetest(ch,action="step",delta=d)
    t0=time.time()
    while True:
        c=get("/api/state")["capture"]
        if c["state"]=="done" and c.get("ready") and not c.get("fetching"): break
        if time.time()-t0>60: raise TimeoutError(c)
        time.sleep(1)
    open(f"{out}/{name}.csv","wb").write(get_raw("/api/capture.csv"))
    r=recent_moves(ch,1)[0]; log.append({"step":name,"runs":[r]}); P(f"{name:22} pulses {r['pulses']} coast {r['coast']} rej {r['rejected']} ms {r['ms']}")
def steps(d,n):
    runs=[]
    for _ in range(n):
        assert valvetest(ch,action="step",delta=d); runs+=recent_moves(ch,1)
    log.append({"step":f"steps {d}x{n}","runs":runs}); P(f"steps {d}x{n}: pulses {sum(r['pulses'] for r in runs)} coast {sum(r['coast'] for r in runs)}")
try:
    setmotor(brake_mode=mode,brake_ms=bms)
    post("/api/valvetest",action="start",ch=ch); time.sleep(1)
    valvetest(ch,action="goto",pos=50); ref("start")
    capstep("cap_open_step",10); capstep("cap_close_step",-10)
    ref("after 2 captured steps")
    steps(10,10); ref("after 10 opens")
    steps(-10,10); ref("after 10 closes")
finally:
    try: post("/api/valvetest",action="end"); P("valve test ended")
    finally: setmotor(brake_mode=0,brake_ms=20)
    json.dump({"ch":ch,"brake_mode":mode,"brake_ms":bms,"steps":log},open(f"{out}/moves.json","w"),indent=1)
