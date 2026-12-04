#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
import sys,time,json,os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drift_test import *
# Usage: VDMOT_URL=... capsteps.py ch out_dir at% delta n   (brake mode 3/40, n captured steps of delta)
ch=int(sys.argv[1]); out=sys.argv[2]; at=float(sys.argv[3]); d=int(sys.argv[4]); n=int(sys.argv[5])
def setmotor(**kw):
    m=dict(get("/api/state")["motor"]); m.update(kw); post("/api/config/motor",**m); time.sleep(1.5)
    print("motor params now",{k:get("/api/state")["motor"][k] for k in("brake_mode","brake_ms")},flush=True)
log=[]
try:
    setmotor(brake_mode=3,brake_ms=40)
    post("/api/valvetest",action="start",ch=ch); time.sleep(1)
    valvetest(ch,action="goto",pos=at)
    for i in range(n):
        post("/api/capture",ch=ch); time.sleep(0.5); assert valvetest(ch,action="step",delta=d)
        t0=time.time()
        while True:
            c=get("/api/state")["capture"]
            if c["state"]=="done" and c.get("ready") and not c.get("fetching"): break
            if time.time()-t0>60: raise TimeoutError(c)
            time.sleep(1)
        open(f"{out}/step{i+1}.csv","wb").write(get_raw("/api/capture.csv"))
        m=recent_moves(ch,1)[0]; log.append(m)
        print(i+1,{k:m[k] for k in('pulses','coast','rejected','inserted','ms','iv_short','iv_long')},flush=True)
finally:
    post("/api/valvetest",action="end"); print("valve test ended",flush=True)
    setmotor(brake_mode=3,brake_ms=40)
    json.dump(log,open(f"{out}/moves.json","w"),indent=1)
