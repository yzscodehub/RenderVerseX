"""Build the headless reference executable using the existing Windows Release SDK and engine libraries."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
SHARED = ROOT/"Tests/ProbeVisibilityValidation/RoomCamera"
sys.path.insert(0, str(SHARED))
import build as tools
from build import TREE, STOCK, SAMPLES, LINK_TARGET, digest, require, write_json

HOME = ROOT/"build/Reference"
UNITS = ("Main", "Room", "Bvh", "Environment", "Transport")
EXE = "PathReference.exe"


def destination(tag):
    require(__debug__ and Path.cwd().resolve() == ROOT and re.fullmatch("[a-z][a-z0-9-]{0,36}",tag),
            "Use a fresh checkout-local run tag")
    require(HOME.parent.resolve(strict=True) == HOME.parent and HOME.resolve() == HOME, "Redirected build root")
    path=HOME/tag
    require(path.resolve()==path and not os.path.lexists(path), "Run path exists or is redirected")
    return path


def verify(pins):
    for name,value in pins.items():
        require(digest(Path(name))==value, "Input changed: "+str(name))


def main(tag):
    work=destination(tag)
    work.mkdir(parents=True)
    log=tools.tlog(SAMPLES,LINK_TARGET,"link")
    src=[p for p in HERE.iterdir() if p.suffix in (".cpp",".h")]
    require({p.stem for p in src if p.suffix==".cpp"}==set(UNITS), "Unexpected reference units")
    pins={str(p):digest(p) for p in (*src,Path(__file__).resolve(),SHARED/"build.py",SHARED/"instrument.py",log)}
    cl,link,libraries,env=tools.msbuild_environment(
        TREE/"CMakeCache.txt",SAMPLES/f"{LINK_TARGET}.vcxproj",work,pins)
    # Only link archives. Never pull in the sample program's entry points.
    links=tools.collect_link_args(log,libraries,pins,[])
    links=[flag for flag in links if not flag.lower().endswith(".obj")]
    require(any(Path(s).name=="RVX_ResourceRuntime.lib" for s in links),"Missing Cooked readers")
    includes=[ROOT/"Source/Runtime"/name/"Include" for name in
              ("ResourceRuntime","AssetContracts","Core","Animation","Geometry","RenderContracts",
               "ShaderContracts","RHI","HAL")]
    flags=["/c","/nologo","/W4","/O2","/Ob2","/MD","/GS","/fp:precise","/EHsc","/utf-8","/std:c++20",
           "/Zc:__cplusplus","/permissive-","/DNDEBUG","/DNOMINMAX","/DWIN32_LEAN_AND_MEAN","/DWIN32","/D_WINDOWS",
           "/DRVX_PLATFORM_WINDOWS=1","/DSPDLOG_SHARED_LIB","/DSPDLOG_COMPILED_LIB","/DSPDLOG_FMT_EXTERNAL",
           "/DFMT_SHARED","/external:W0","/external:I",str(TREE/"vcpkg_installed/x64-windows/include"),
           *("/I"+str(p) for p in includes)]
    commands={}
    objects=[]
    for name in UNITS:
        target=work/(name+".obj")
        deps=work/(name+".includes.json")
        argv=[*flags,"/sourceDependencies",str(deps),"/Fo"+str(target),str(HERE/(name+".cpp"))]
        tools.invoke(cl,subprocess.list2cmdline(argv),name,work,env,commands)
        objects.append(target)
        for file in json.loads(deps.read_text(encoding="utf-8-sig"))["Data"]["Includes"]:
            path=Path(file).resolve(strict=True)
            if path.is_relative_to(ROOT) and str(path) not in pins:
                pins[str(path)]=digest(path)
    exe=work/EXE
    tools.invoke(link,subprocess.list2cmdline(["/OUT:"+str(exe),*map(str,objects),*links]),
                 "link",work,env,commands)
    verify(pins)
    write_json(work/"result.json",dict(schema="RVX.PathReference.Build.v1",image=EXE,
               sha256=digest(exe),sources=pins,commands=commands,
               objects={p.name:digest(p) for p in objects}))
    print("Headless CPU reference",exe,digest(exe),flush=True)


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(**vars(parser.parse_args()))
