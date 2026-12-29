#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
import sys,time,json,os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drift_test import *
# Usage: VDMOT_URL=... capmove.py ch out_dir name from% to%  (brake mode 3/40, open reference before and after)
ch=int(sys.argv[1]); out=sys.argv[2]; name=sys.argv[3]; a=float(sys.argv[4]); b=float(sys.argv[5])
def setmotor(**kw):
    m=dict(get("/api/state")["motor"]); m.update(kw); post("/api/config/motor",**m); time.sleep(1.5)
    print("motor params now",{k:get("/api/state")["motor"][k] for k in("brake_mode","brake_ms")},flush=True)
try:
    setmotor(brake_mode=3,brake_ms=40)
    post("/api/valvetest",action="start",ch=ch); time.sleep(1)
    valvetest(ch,action="goto",pos=a)
    r,_=reference(ch,"open"); print("ref open before: drift",r['pulses']-r['target_pulses'],flush=True)
    post("/api/capture",ch=ch); time.sleep(0.5); valvetest(ch,action="goto",pos=b)
    t0=time.time()
    while True:
        c=get("/api/state")["capture"]
        if c["state"]=="done" and c.get("ready") and not c.get("fetching"): break
        if time.time()-t0>90: raise TimeoutError(c)
        time.sleep(1)
    open(f"{out}/{name}.csv","wb").write(get_raw("/api/capture.csv"))
    m=recent_moves(ch,1)[0]; print(name,{k:m[k] for k in('open','from','to','pulses','coast','rejected','inserted','resync','pattern','ms','iv_short','iv_long')},flush=True)
    r,_=reference(ch,"open"); print("ref open after: drift",r['pulses']-r['target_pulses'],"pulses",r['pulses'],"expected",r['target_pulses'],flush=True)
finally:
    post("/api/valvetest",action="end"); print("valve test ended",flush=True)
    setmotor(brake_mode=3,brake_ms=40)
