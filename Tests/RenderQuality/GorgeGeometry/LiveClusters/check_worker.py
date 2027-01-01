"""Compile the real Live worker in a separate CPU-only test executable."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

import build_live as live
from build import ROOT, SAMPLES, LINK_TARGET, TREE, compile_unit, digest, invoke, msbuild_environment, require, write_json


def main(tag, archive, tree):
    require(tree in ("win_x64_release","win_x64_gfx24_hardware_rt_release") and
            all(re.fullmatch(r"[a-z][a-z0-9-]{0,42}",s) for s in (tag,archive)), "Expected local inputs")
    directory = ROOT/"build/N0"/tag
    path = ROOT/"build/DXRecovery"/archive/"geometry.rvpages"
    require(Path.cwd().resolve()==ROOT and directory.resolve()==directory and path.resolve(strict=True)==path,
            "Invalid worker location")
    directory.mkdir()
    module = ROOT/"build"/tree/"Source/Runtime"
    libraries = [module/name/"Release"/f"RVX_{name}.lib" for name in ("ResourceRuntime","Core")]
    source = live.HERE/"WorkerChecks.cpp"
    files = [source,Path(__file__).resolve(),Path(live.__file__).resolve(),path,*libraries, *live.HERE.glob("*.h"),
             *live.WALK.glob("*.h"),*live.walk.CLUSTER.glob("*.h"),live.HERE.parent/"GorgeRocks.h",
             ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/VirtualGeometryPageCache.cpp",
             ROOT/"Source/Runtime/ResourceRuntime/Private/Cooked/VirtualGeometryPages.cpp",
             ROOT/"Source/Runtime/ResourceRuntime/Include/Resource/Cooked/VirtualGeometryPageCache.h",
             ROOT/"Source/Runtime/ResourceRuntime/Include/Resource/Cooked/VirtualGeometryPages.h",
             ROOT/"Source/Runtime/ResourceRuntime/Include/Resource/Cooked/VirtualGeometryCluster.h"]
    pins = {str(p):digest(p) for p in files}
    commands = {}
    compiler,linker,_,env = msbuild_environment(TREE/"CMakeCache.txt",SAMPLES/f"{LINK_TARGET}.vcxproj",directory,pins)
    units,_,includes = live.walk.cluster.settings(False)
    unit, = (s for s in units if Path(s[0]).stem=="OpaquePass")
    include = (*includes[unit[0]],live.walk.CLUSTER,live.WALK,ROOT/"Source/Runtime/ResourceRuntime/Include")
    with tempfile.TemporaryDirectory(dir=directory) as work:
        env["TMP"]=env["TEMP"]=work
        obj,record = compile_unit(unit,compiler,directory,env,pins,commands,
            source_transform=lambda *_:source.read_text(encoding="utf-8"),include_dir=live.HERE,
            unit_suffix="worker",extra_includes=include)
        exe = directory/"CheckWorker.exe"
        args = ["/NOLOGO","/INCREMENTAL:NO","/SUBSYSTEM:CONSOLE","/OPT:REF","/OUT:"+str(exe),str(obj),
                *map(str,libraries)]
        invoke(linker,subprocess.list2cmdline(args),"link",directory,env,commands)
        tested = subprocess.run([str(exe),str(path)],cwd=directory,env=env,timeout=60,capture_output=True)
        (directory/"test.log").write_bytes(tested.stdout+tested.stderr)
        require(tested.returncode==0 and b"Verified 153472 native triangles" in tested.stdout,
                ("Failed worker controls",tested.returncode,tested.stdout,tested.stderr))
    require(all(digest(Path(name))==sha for name,sha in pins.items()),"Changed CPU worker inputs")
    write_json(directory/"result.json",dict(passed=True,inputs=pins,commands=commands,record=record,
                                             exe=digest(exe),log=digest(directory/"test.log")))
    print(tested.stdout.decode("ascii"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    parser.add_argument("--archive",required=True)
    parser.add_argument("--tree",required=True)
    main(**vars(parser.parse_args()))
