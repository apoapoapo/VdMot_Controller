#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Does the stored holdoff hint survive an STM32 reset? Resets the STM32,
waits until all valves stand, then makes only short closing steps from the
open end (no long closing run that could learn the hint again) and
captures the last ones. Brake mode 3 / 40 ms, reset to 0 afterwards.

Usage: VDMOT_URL=... reset_hint_test.py <ch> <out dir> [steps captured]"""
import sys,time,json,os; sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from drift_test import *
ch=int(sys.argv[1]); out=sys.argv[2]; n=int(sys.argv[3]) if len(sys.argv)>3 else 35; ncap=int(sys.argv[4]) if len(sys.argv)>4 else 4
os.makedirs(out,exist_ok=True); log={"steps":[]}
def P(*a): print(time.strftime('%H:%M:%S'),*a,flush=True)
def setmotor(**kw):
    m=dict(get("/api/state")["motor"]); m.update(kw); post("/api/config/motor",**m); time.sleep(1.5)
    P("motor params now",{k:get("/api/state")["motor"][k] for k in("brake_mode","brake_ms")})
def all_idle():
    st=get("/api/state"); return st["link"]["state"]=="connected" and all(v["mode"] not in MOVING for v in st["valves"])
boot=get("/api/state")["stm"]["boot_count"]
post("/api/stm32/reset"); P("STM32 reset sent, boot count was",boot)
t0=time.time()
while True:
    time.sleep(3)
    try:
        st=get("/api/state")
        if st["stm"]["boot_count"]!=boot and all_idle():
            time.sleep(5)
            if all_idle(): break
    except Exception as e: pass
    if time.time()-t0>300: raise TimeoutError("valves not idle after reset")
st=get("/api/state"); P("STM32 back, boot count",st["stm"]["boot_count"],"uptime",st["diag"]["stm_uptime_s"],"s")
P("valves",[(v["ch"],v["mode"],v["actual"]) for v in st["valves"][:6]]); log["after_reset"]=st["valves"][:6]
try:
    setmotor(brake_mode=3,brake_ms=40)
    post("/api/valvetest",action="start",ch=ch); time.sleep(1)
    valvetest(ch,action="goto",pos=100)
    for i in range(n+ncap):
        cap=i>=n
        if cap: post("/api/capture",ch=ch); time.sleep(0.5)
        assert valvetest(ch,action="step",delta=-10)
        if cap:
            t1=time.time()
            while True:
                c=get("/api/state")["capture"]
                if c["state"]=="done" and c.get("ready") and not c.get("fetching"): break
                if time.time()-t1>60: raise TimeoutError(c)
                time.sleep(1)
            open(f"{out}/step{i+1}.csv","wb").write(get_raw("/api/capture.csv"))
        m=recent_moves(ch,1)[0]; log["steps"].append(m)
        P(i+1,{k:m[k] for k in('from','to','pulses','coast','rejected','inserted','ms')})
finally:
    try: post("/api/valvetest",action="end"); P("valve test ended")
    finally: setmotor(brake_mode=0,brake_ms=20)
    json.dump(log,open(f"{out}/moves.json","w"),indent=1)
