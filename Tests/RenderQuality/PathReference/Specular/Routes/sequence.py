"""Check a full deterministic epoch at each of eight fixed jitter phases."""
import argparse
from pathlib import Path
import struct

import probe
import sequence_host
from probe import capture,evidence,np,require,verify,digest,readback,HOME,ROOT
from capture import finish,read,write_json,destination

ROW=struct.Struct("<QQQ64I")


def timeline(folder,shot):
    payload=(folder/"sequence.bin").read_bytes()
    frames=list(ROW.iter_unpack(payload))
    byseq={r[0]:r for r in frames}
    final=shot["frame"]
    require(len(frames)==len(byseq) and final in byseq,"Missing presentation at the target frame")
    tail=[byseq[n] for n in range(final-359,final+1)]
    camera=evidence.track(folder,shot)
    require(list(ROW.unpack_from((folder/"retrace.bin").read_bytes()))[2:]==list(tail[-1][2:]),
            "Last diagnostic counters differ from exact submission")
    readings=[]
    for t,row in enumerate(tail):
        seq,tick,completion,*w=row
        require(t==tick==camera[t][0] and completion>0 and (not t or completion>tail[t-1][2]) and
                w[0]==w[24]==2560*1440 and w[2]==w[12]+w[13]+w[14] and w[15]==w[27]==w[13]+w[14] and
                w[16]==0x434f4154 and w[36]==0x53504631 and w[39]==seq and w[37]==shot["mode"] and
                w[41]==shot["samples"] and not(w[1] or w[11] or w[25] or any(w[4:8])),
                "Missing, dirty, or foreign sequence record")
        if t>=8:
            require(camera[t][1:-1]==camera[t%8][1:-1],"Inconsistent fixed pose or jitter phase")
        readings.append(dict(frame=seq,tick=t+1,phase=t%8,completion=completion,
                             one=w[13],partial=w[14],eligible=w[2],reuse=w[34],rays=w[8]))
    phases=[]
    for phase in range(8):
        samples=readings[phase::8]
        values=[r["one"] for r in samples]
        phases.append(dict(phase=phase,minimum=min(values),maximum=max(values),spread=max(values)-min(values),
                           steps=[dict(tick=b["tick"],before=a["one"],after=b["one"])
                                  for a,b in zip(samples,samples[1:]) if abs(b["one"]-a["one"])>230]))
    return dict(phases=phases,rows=readings)


def main(tag,build,package,programs,variant):
    root=destination(tag)
    require(build=="spec-sequence-host","Dedicated sequence host required")
    _,shaders,expected,_,pins=probe.sources("spec-main-host",package,programs,variant,False)
    hp=HOME/build/"result.json"
    exe=HOME/build/sequence_host.EXE
    require((hp.relative_to(ROOT).as_posix(),digest(hp)) in evidence.receipts(),"Unbound sequence host")
    binary=read(hp)
    require(binary["schema"]==sequence_host.SCHEMA and Path(binary["image"])==exe and
            binary["imageSHA256"]==digest(exe) and binary["stock"]==digest(capture.STOCK),"Wrong sequence image")
    for p in (exe,hp,Path(__file__).resolve(),Path(sequence_host.__file__).resolve()):
        pins[p]=digest(p)
    for table in (binary["sources"],binary["inputs"]):
        for k,h in table.items():
            require(pins.setdefault(Path(k),h)==h,"Different host sources")
    verify(pins)
    root.mkdir()
    report=dict(schema="RVX.Specular.Sequence.v1",passed=False,variant=variant,build=build,
                package=package,programs=programs,pins={str(k):v for k,v in pins.items()},runs=[])
    try:
        app=root/"app"
        files=finish.room.stage(app,shaders)
        probe.shutil.copyfile(exe,app/exe.name)
        files[exe.name]=digest(exe)
        require(finish.inventory(app)==files and capture.cook.inventory(app/"Shaders")==expected,"Wrong stage")
        commit=probe.subprocess.check_output(["git","rev-parse","HEAD"],text=True,
                            creationflags=probe.subprocess.CREATE_NO_WINDOW).strip()
        for mode,budget,adaptive in ((3,2,False),(3,8,True),(0,16,False)):
            label=tag+"-"+str(budget)
            row,d=probe.launch(root/label,app,None,mode,budget,adaptive,commit,"hold",2603,False)
            row.update(folder=label,mode=mode,samples=budget,adaptive=adaptive)
            row.update(timeline(d,row))
            print(label,[(p["spread"],len(p["steps"])) for p in row["phases"]],flush=True)
            report["runs"].append(row)
            require(finish.inventory(app)==files,"Changed staged application")
        verify(pins)
        report.update(passed=True,repeatable=all(p["spread"]<=230 for r in report["runs"] for p in r["phases"]))
    finally:
        write_json(root/"result.json",report)


if __name__=="__main__":
    cli=argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    for k in ("build","package","programs"):
        cli.add_argument("--"+k,required=True)
    cli.add_argument("--variant",choices=("base","grid",*probe.variants.VARIANTS),required=True)
    main(**vars(cli.parse_args()))
