"""Measure the post-Size output and midband decay of an unregistered 480L AU."""
import argparse
import csv
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import wave

import numpy as np

from tools.measure_hall_size_realtime import REALTIME, STAGE

RATE = 48000
BLOCK = 256
SCALE = 131072
HOST = REALTIME / "au-probe-smoke"
STOCK = STAGE / "hall-size-cycle-v410/candidate/Lexicon480LProbe.component/Contents/MacOS/Lexicon480LProbe"
SCALES = STAGE / "hall-size-cycle-v410/maps/hall-dependent.tsv"
LABELS = {}
with SCALES.open() as stream:
    for row in csv.DictReader(stream, delimiter="\t"):
        if int(row["index"]) == 2:
            LABELS[int(row["size"]),int(row["dco_group"]),int(row["word"])] = row["display"]
DEFAULT_WORD = 41


def edit(sec, parameter, value):
    word = struct.unpack("<I", struct.pack("<f", value))[0]
    return round(sec * RATE), 0x10000 + parameter, word


def burst():
    n = 6144
    noise = np.random.default_rng(480410).uniform(-1, 1, (n, 2))
    edge = np.sin(np.linspace(0, np.pi / 2, 128)) ** 2
    noise[:128] *= edge[:, None]
    noise[-128:] *= edge[::-1, None]
    return np.rint(0.55 * SCALE * noise).astype("<i4")


def make_signal(seconds, starts):
    signal = np.zeros((round(seconds * RATE), 2), dtype="<i4")
    hit = burst()
    for sec in starts:
        i = round(sec * RATE)
        signal[i:i+len(hit)] = hit
    return signal


def levels(samples):
    dc = np.mean(samples, axis=0)
    return dict(ac_dbfs=db(np.mean((samples-dc)**2) / SCALE**2),
                peak_dbfs=db((np.max(np.abs(samples)) / SCALE)**2),
                dc_codes=dc.tolist(), clipped=int(np.sum((samples <= -SCALE) | (samples >= SCALE-1))))


def db(energy):
    return float(10*np.log10(energy)) if energy > 0 else None


def bands(samples):
    # Hann short-time power, averaged in both channels. Ignore DC in all bands.
    n, hop = 2048, 480
    windows = np.lib.stride_tricks.sliding_window_view(samples, n, axis=0)[::hop]
    hann = np.hanning(n)
    spectrum = np.fft.rfft((windows-windows.mean(axis=2, keepdims=True))*hann, axis=2)
    power = (np.abs(spectrum)**2).mean(axis=1) * (2/(n*(hann@hann)*SCALE**2))
    f = np.fft.rfftfreq(n, 1/RATE)
    t = (np.arange(len(windows))*hop + n/2) / RATE
    return t, {label: power[:, (f>=lo)&(f<hi)].sum(axis=1)
               for label,lo,hi in (("wide",24,20000),("oct500",354,707),("oct1k",707,1414),("oct2k",1414,2828))}


def decay(samples, reference_end):
    # Truncate backward integration at the first approach to the stationary
    # floor. Fit T20 only above that floor, and report duration and fit quality.
    x = samples[reference_end:]
    t, powers = bands(x)
    result = {}
    for band,p in powers.items():
        floor = float(p[-100:].mean())
        peak = p.max()
        if peak == 0:
            result[band] = dict(t20_s=None, reason="silent")
            continue
        peak_at = int(np.argmax(p))
        # Late level and its trend distinguish a stationary floor from a tail
        # still decaying at the end of the record.
        late = {str(s):db(float(p[(t>=s)&(t<s+.25)].mean())) for s in (0.25,0.5,1,2,4,6,8) if t[-1]>s+.25}
        smooth = np.convolve(p, np.ones(10)/10, mode="valid")
        limit = max(floor*10, 1e-25)
        end = next((i for i in range(peak_at,len(smooth)-20) if np.max(smooth[i:i+20]) < limit), len(p))
        row = dict(first_power_peak_s=float(t[peak_at]),peak_dbfs=db(peak),last_second_dbfs=db(floor),
                   levels_dbfs=late,integration_end_s=float(t[min(end,len(t)-1)]),t20_s=None)
        if end>peak_at+4:
            edc = np.cumsum(np.maximum(p[:end]-floor,0.0)[::-1])[::-1]
            if edc[0]>0:
                curve = 10*np.log10(np.maximum(edc/edc[0],1e-30))
                interval = np.where((curve<=-5)&(curve>=-25))[0]
                if len(interval)>=5:
                    slope,intercept=np.polyfit(t[interval],curve[interval],1)
                    prediction=intercept+slope*t[interval]
                    r2=1-float(np.sum((curve[interval]-prediction)**2)/np.sum((curve[interval]-curve[interval].mean())**2))
                    # The end of the fitted region must have a 10 dB power
                    # margin over the estimated floor. Flag a bad straight fit.
                    last=int(interval[-1])
                    if np.mean(p[max(last-4,0):last+1])>limit and r2>=.95 and slope<0:
                        row.update(t20_s=float(-60/slope),r_squared=r2,
                                   fit_interval_s=[float(t[interval[0]]),float(t[last])])
        result[band]=row
    return result


def wav(path, pcm):
    codes = (pcm.astype("<i4") << 6).view(np.uint8).reshape(-1,4)[:,:3].copy()
    with wave.open(str(path),"wb") as w:
        w.setparams((2,3,RATE,0,"NONE","not compressed"))
        w.writeframes(codes.tobytes())


def render(binary, directory, name, signal, edits, host=HOST):
    fixture=directory/(name+".input")
    with fixture.open("wb") as f:
        f.write(struct.pack("<II",len(signal),len(edits)))
        f.write(signal.tobytes())
        for event in sorted(edits):
            f.write(struct.pack("<III",*event))
    output=directory/(name+".pcm")
    run=subprocess.run([host,binary,fixture,output,directory/(name+".csv"),str(BLOCK)],capture_output=True,text=True)
    record=dict(events=edits,frames_in=len(signal),input_sha256=hashlib.sha256(signal.tobytes()).hexdigest(),
                status=run.returncode,host=run.stdout.strip(),error=run.stderr.strip())
    if run.returncode:
        return None,record
    raw=output.read_bytes()
    if len(raw)!=(len(signal)+1)*8:
        raise ValueError(f"{name}: truncated render")
    record["pcm_sha256"]=hashlib.sha256(raw).hexdigest()
    return np.frombuffer(raw,"<i4").reshape(-1,2),record


# Each run starts a fresh AU. Keep the edit spacing, audio and clock fixed
# across branches, including the branch that remains on Hall.
def size_cases():
    moves=[edit(t,45,v) for t,v in ((.5,31),(.76,0),(1.02,30))]
    drag=[edit(.5+i*.012,45,v) for i,v in enumerate([31,*range(30,-1,-1),*range(1,31)])]
    hop=[edit(4.5,1,1),edit(4.625,1,0)]
    excitation=[.4,1.8,5.25]
    cases={}
    for name, changes, starts in [
        ("untouched",[],excitation),("size",moves,excitation),("size-return",moves+hop,excitation),
        ("size-silent",moves,[]),("drag-return",drag+hop,excitation),
        ("effects-size-return",[edit(.1,18,10)]+moves+hop,excitation)]:
        cases[name]=(make_signal(8.5,starts),changes)
    return cases


def recovery_cases():
    # Let rapid automation settle on Hall. Branch only at the final strike
    # so subtracting the quiet take isolates the response to that input.
    path = [(0.5,31),(0.76,0),(1.02,30)]
    drag = [(0.5+i*0.012,v) for i,v in enumerate([31,*range(30,-1,-1),*range(1,31)])]
    for kind, moves in (("one",path[:1]),("back",[(0.5,31),(0.85,30)]),("cycle",path),
                        ("drag",drag),("playing",path)):
        edits = [edit(t,45,v) for t,v in moves]
        for quiet in (True,False):
            starts = [] if kind=="playing" else [0.4]
            signal = make_signal(9,starts if quiet else starts+[6.5])
            if kind=="playing":
                # Drive both converters continuously through every restart.
                hit = burst()
                signal[RATE//4:RATE//4+12*len(hit)] = np.tile(hit,(12,1))
            yield kind + ("-quiet" if quiet else "-strike"), (signal,edits)


def verify_recovery(directory, cases):
    results = {}
    for kind in ("one","back","cycle","drag","playing"):
        def take(suffix):
            name = kind + suffix
            if cases[name]["status"]:
                raise ValueError(f"{name} render failed")
            return np.fromfile(directory/(name+".pcm"),"<i4").reshape(-1,2).astype(float)
        quiet, strike = take("-quiet"), take("-strike")
        residue = levels(quiet[int(5.5*RATE):int(6.5*RATE)])
        # All windows lie after the end (6.628 s) of the excitation.
        wet = strike[int(6.65*RATE):int(7.5*RATE)] - quiet[int(6.65*RATE):int(7.5*RATE)]
        peak = np.max(np.abs(wet),axis=0).tolist()
        checks = dict(same_prefix=np.array_equal(quiet[:int(6.5*RATE)],strike[:int(6.5*RATE)]),
                      clean_dc=max(map(abs,residue["dc_codes"])) < 64,
                      clean_ac=residue["ac_dbfs"] is None or residue["ac_dbfs"] < -90,
                      new_stereo_wet=min(peak)>SCALE*0.01,
                      unclipped=np.all(np.abs(strike)<SCALE-1).item())
        results[kind] = dict(passed=all(checks.values()),checks=checks,
                             pre_strike=residue,after_strike_peak_codes=peak)
    return results


def tail_cases():
    # RT coordinate stays in the AU's factory-size seconds. The 68008's
    # dependent display is captured separately for the selected Size and DCO.
    for name,size,word,dco in [
        ("short",30,6,7),("factory",30,41,7),("long",30,58,7),("max37",30,63,7),
        ("max38",31,63,7),("max38-reverb0",31,63,0),("max38-effects0",31,63,10)]:
        changes=[]
        if size!=30: changes.append(edit(.1,45,size))
        if dco!=7: changes.append(edit(.35,18,dco))
        if word!=DEFAULT_WORD: changes.append(edit(.65,3,float(LABELS[30,0,word].split()[1])))
        yield name,changes,LABELS[size,10 if dco>=10 else 0,word]


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out",type=Path)
    parser.add_argument("--binary",type=Path,default=STOCK)
    parser.add_argument("--host",type=Path,default=HOST)
    parser.add_argument("--section",choices=("size","tail","recovery"),required=True)
    parser.add_argument("--require-recovery",action="store_true",help="Fail if any recovery comparison fails")
    args=parser.parse_args()
    if args.require_recovery and args.section!="recovery":
        parser.error("--require-recovery requires --section recovery")
    args.out.mkdir(parents=True,exist_ok=True)
    result=dict(binary=str(args.binary),binary_sha256=hashlib.sha256(args.binary.read_bytes()).hexdigest(),cases={})
    path=args.out/(args.section+"-measurements.json")
    if args.section in ("size","recovery"):
        cases = size_cases().items() if args.section=="size" else recovery_cases()
        for name,(signal,actions) in cases:
            pcm,r=render(args.binary,args.out,name,signal,actions,host=args.host)
            if pcm is not None:
                r["windows"]={str(a):levels(pcm[round(a*RATE):round(b*RATE)].astype(float)) for a,b in
                              ((1.5,1.79),(2.4,2.7),(3.8,4.45),(4.8,5.2),(5.4,5.7),(7.7,8.35))}
                if args.section=="size":
                    wav(args.out/(name+".wav"),pcm)
            result["cases"][name]=r
            path.write_text(json.dumps(result,indent=2)+"\n")
            print(name,r["status"],r.get("windows",{}).get("3.8",{}),r["error"],flush=True)
        if args.section=="recovery":
            result["recovery"] = verify_recovery(args.out,result["cases"])
            path.write_text(json.dumps(result,indent=2)+"\n")
            if args.require_recovery and not all(c["passed"] for c in result["recovery"].values()):
                raise SystemExit("Hall recovery failed")
    else:
        signal=make_signal(10.3,[1.15])
        end=round(1.15*RATE)+len(burst())
        for name,actions,label in tail_cases():
            pcm,r=render(args.binary,args.out,name,signal,actions,host=args.host)
            if pcm is not None:
                r["mid_display"]=label
                r["tail"]=decay(pcm.astype(float),end)
                r["pre_excitation"]=levels(pcm[round(.9*RATE):round(1.14*RATE)].astype(float))
                wav(args.out/(name+".wav"),pcm)
            result["cases"][name]=r
            path.write_text(json.dumps(result,indent=2)+"\n")
            t=r.get("tail",{}).get("oct1k",{})
            print(name,label,r["status"],t.get("t20_s"),t.get("levels_dbfs"),r["error"],flush=True)

if __name__=="__main__":
    main()
