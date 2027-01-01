"""Compile every independent visibility entry for DXIL and Vulkan without starting a GPU."""
import argparse
import re
import shutil
import subprocess
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from cooked import require
from stage import HOME, ROOT, digest, save


def main(tag):
    require(ROOT == Path.cwd().resolve() and HOME.resolve()==HOME and re.fullmatch("[a-z][a-z0-9-]{0,34}",tag),
            "Expected fresh build tag")
    compiler, validator = shutil.which("dxc"), shutil.which("spirv-val")
    require(compiler and validator, "Install the project DXC and Vulkan SDK toolchain before this optional check")
    folder = HOME/tag
    folder.mkdir()
    source = HERE/"ResolveShader.h"
    text, = re.findall(r'RVX_SOURCE\s*=\s*R"\((.*?)\)";', source.read_text(encoding="utf-8"), re.S)
    shader = folder/"Visibility.hlsl"
    with shader.open("x", encoding="utf-8") as file:
        file.write(text)
    programs = []
    for backend in ("dx12","vulkan"):
        extra = ["-D","RVX_VB_Y_SIGN=-1.0"] if backend=="dx12" else [
            "-D","RVX_VB_Y_SIGN=1.0","-spirv","-fvk-use-dx-position-w","-fvk-use-dx-layout","-fspv-target-env=vulkan1.2"]
        entries = ("VSReference","PSReference","VSVisibility","PSVisibility","VSFullScreen","PSResolve")
        for name in (*entries,"PSResolveSnap","VSVisibilityFit","PSVisibilityFit","PSResolveFit"):
            correct = name.endswith("Fit")
            snap = name in ("PSResolveSnap","PSResolveFit")
            entry = name.removesuffix("Fit").removesuffix("Snap")
            binary = folder/(name+(".dxil" if backend=="dx12" else ".spv"))
            cmd = [compiler,str(shader),"-E",entry,"-T",entry[:2].lower()+"_6_0","-HV","2021",
                   "-Zpc","-Zi","-Qembed_debug","-O3","-Fo",str(binary),"-D","RVX_VB_SNAP="+str(int(snap)),
                   "-D","RVX_VB_CORRECT="+str(int(correct)),*extra]
            subprocess.run(cmd,check=True,cwd=folder,timeout=90)
            if backend=="vulkan":
                subprocess.run([validator,"--target-env","vulkan1.2",str(binary)],check=True,cwd=folder,timeout=90)
            programs.append(dict(entry=entry,snap=snap,correct=correct,backend=backend,command=cmd,digest=digest(binary)))
    save(folder/"result.json",dict(source=digest(source),programs=programs,
                                  tools={s:digest(Path(s))for s in (compiler,validator)}))
    print(len(programs),"shader entries compiled. All SPIR-V modules passed validation.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tag")
    main(parser.parse_args().tag)
