"""Verify the exact test AU's clock traces and its saved Hall coordinates."""
import csv
import json
from pathlib import Path
import struct
import subprocess

from tools.measure_hall_size_realtime import clock_image, digest
from tools.verify_hall_reset_clock import save_wave
from tools.verify_hall_size_cycle import EVENT, OUT, ROOT, TOTAL


def audit_state(host, binary, out):
    with (OUT/"maps/hall-dependent.tsv").open() as stream:
        labels = {(int(r["size"]),int(r["dco_group"]),int(r["index"])):r["display"]
                  for r in csv.DictReader(stream,delimiter="\t")
                  if (r["index"],r["word"]) in {("2","41"),("5","190")}}
    def check(size,mode):
        meters = {0:4,30:37,31:38}[size]
        return [f"check 45 {size} {meters} METERS",
                f"check 18 {mode} {'EFFECTS 0' if mode==10 else 'REVERB 7'}",
                f"check 3 2.19 {labels[size,10 if mode==10 else 0,2]}",
                f"check 5 190 {labels[size,10 if mode==10 else 0,5]}"]
    def run(name,commands):
        plan = out/(name+".tsv")
        plan.write_text("\n".join(commands)+"\n")
        return subprocess.run([str(host),"--larc-audit",str(binary),str(plan)],check=True,
                              capture_output=True,text=True).stdout.strip()
    size_file,dco_file = out/"saved-size.f32",out/"saved-dco.f32"
    saved = run("store",[*check(30,7),"class-info 0","render 8192","set 45 31","render 16384",*check(31,7),
                        "set 1 1","render 4096",*check(31,7),"set 45 0","set 18 10",
                        "render 4096",*check(0,10), f"save-word 45 {size_file}",f"save-word 18 {dco_file}",
                        "set 1 0","render 16384",*check(0,10),f"render 16384 {out/'return.pcm'}"])
    restored = run("restore",[f"load-word 45 {size_file}",f"load-word 18 {dco_file}",
                              "render 16384",*check(0,10),f"render 16384 {out/'restored.pcm'}"])
    run("direct",["set 45 0","set 18 10","render 16384",*check(0,10),f"render 16384 {out/'direct.pcm'}"])
    if (out/"direct.pcm").read_bytes() != (out/"restored.pcm").read_bytes():
        raise ValueError("Restored Hall differs from a fresh AU configured directly")
    wet = {}
    for kind in ("return","restored"):
        frames = list(struct.iter_unpack("<ii",(out/(kind+".pcm")).read_bytes()))
        after = [i for i in range(34,len(frames)) if frames[i] != (0,0)]
        if not after:
            raise ValueError(f"No response after the new input in {kind}")
        wet[kind] = dict(first=after[0],last=after[-1],nonzero_frames=len(after))
    return dict(store=saved,load=restored,saved_coordinates=[struct.unpack("<f",p.read_bytes())[0]
                for p in (size_file,dco_file)],restored_matches_direct=True,wet=wet)


def witness(binary,out):
    host = out/"wcs-host"
    includes = ["-I",str(ROOT/"native"),"-I",str(binary.parents[3])]
    flags = ["clang++","-std=c++20","-O3","-Wall","-Wextra","-Werror","-DLEX480_HALL_SIZE_CONTROL"]
    frameworks = ["-framework","AudioToolbox","-framework","CoreFoundation"]
    subprocess.run([*flags,*includes,"-DLEX480_EXTERNAL_UNIT","-fvisibility=hidden","-Wl,-dead_strip",
                    "-Wl,-undefined,dynamic_lookup",str(ROOT/"tools/hall_ready_au.cpp"),*frameworks,"-o",str(host)],check=True)
    audit = out/"state-host"
    subprocess.run([*flags,*includes,str(ROOT/"tools/au_probe_smoke.cpp"),*frameworks,"-o",str(audit)],check=True)
    result = dict(executable_sha256=digest(binary),state=audit_state(audit,binary,out),runs=[])
    for grant in (79,92):
        directory = out/f"{grant}T"
        image = clock_image(binary,directory,grant)
        capture = directory/"hall/capture-fetches"
        for mode,signal in (("cycle","7"),("cycle","0"),("cycle","noise"),("cycle-effects","7")):
            name = f"{mode}-{signal}"
            pcm = directory/(name+".pcm")
            table = directory/(name+".tsv")
            if name=="cycle-7":
                capture.touch()
            with table.open("w") as stream:
                subprocess.run([str(host),str(image),mode,signal,str(pcm)],check=True,stdout=stream)
            capture.unlink(missing_ok=True)
            with table.open() as stream:
                rows = list(csv.DictReader(stream,delimiter="\t"))
            if len(rows)*256 != TOTAL or any(r["status"]!="0" for r in rows):
                raise ValueError("Interrupted internal AU render")
            files = [pcm,pcm.with_suffix(".pcm.events"),pcm.with_suffix(".pcm.contexts")]
            matches = {p.name:p.read_bytes()==(OUT/f"{grant}T"/p.name).read_bytes() for p in files}
            events = list(EVENT.iter_unpack(files[1].read_bytes()))
            result["runs"].append(dict(grant=grant,case=name,archived_matches=matches,pcm_sha256=digest(pcm),
                wcs_writes=sum(e[2]==0 for e in events),page_edges=sum(e[2]==11 for e in events),
                fetch_records=sum(e[2]==27 for e in events),events_sha256=digest(files[1])))
            if grant==79 and name=="cycle-7":
                result["wav"]=save_wave(out/"Large-Hall-37-38-4-37.wav",pcm.read_bytes())
    result["ok"] = all(all(r["archived_matches"].values()) for r in result["runs"])
    (out/"state-and-wcs.json").write_text(json.dumps(result,indent=2)+"\n")
    if not result["ok"]:
        raise ValueError("Changed PCM, bus events or controller RAM")
    return result


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary",type=Path)
    parser.add_argument("output",type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True,exist_ok=True)
    witness(args.binary.resolve(),args.output.resolve())
