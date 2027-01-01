"""Fixed-profile real Cooked clearcoat, local probe and primary glass observations."""
import argparse
from hashlib import sha256
from pathlib import Path
import sys

import numpy as np

import material_host as host
import package as derived
import probe
import transparency

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
import capture
import evidence
from capture import HOME, require
from views import VIEWS

SCHEMA = "RVX.Specular.MaterialCapture.v1"


def placement(values, row, box):
    """Controls come from the actual 1968-byte PSResolve upload, not just the scene request."""
    floats = np.frombuffer(values[-1],dtype="<f4")
    words = floats.view("<u4")
    cam = row["controls"]["camera"]
    require(values.shape == (14,1968) and list(floats[:2]) == [2560,1440] and
            list(floats[4:6]) == [1280,720] and list(words[12:15]) == [64,6,12] and
            np.array_equal(floats[16:19],cam["eye"]) and np.array_equal(floats[476:492],cam["vp"]) and
            np.array_equal(floats[460:476],cam["inverse"]) and floats[26]==1., "Stale Resolve upload or camera")
    enabled = box["enabled"]
    ready = (int(words[15])>>2)&255
    require(ready==int(enabled) and floats[25]==int(enabled) and floats[27]>=1, "Unexpected ready box mask")
    out = dict(ready=ready,levels=int(floats[27]),flags=int(words[15]),sha256=sha256(values).hexdigest())
    if enabled:
        inv, world = np.eye(4), np.eye(4)
        world[:3,3] = box["center"]
        inv[:3,3] = -world[:3,3]
        for actual, expected in ((floats[44:47],box["center"]), (floats[76:79],box["extent"]),
                                 (floats[108:124].reshape(4,4).T,world), (floats[236:252].reshape(4,4).T,inv),
                                 (floats[364:367],box["boxProjectionSize"]), (floats[396:399],box["boxProjectionOffset"]),
                                 (floats[428:431],[box["blendDistance"]/min(box["extent"]),0,1])):
            require(np.allclose(actual,expected,rtol=0,atol=2e-6),"Probe bounds, projection or volume differ")
        require(words[36]==box["priority"] and floats[27]>1 and 0<floats[28]<=1,
                "Local probe not selected by the real camera")
        out.update(priority=int(words[36]),viewWeight=float(floats[28]),blend=float(floats[428]))
    return out


def validate_surface(p, before, api, mode, passes):
    """The diagnostic record is a shader conversion, not a readback of the stored image.

    Immediately after reflection, the sky pass replaces the clear color at
    far depth. Validate that class separately, then the original receiver
    color, including backend-specific half conversions on this measured GPU.
    """
    order = ["CoatFilterResolve","CoatReadback","SSRRouteReadback","SkyboxPass",
             transparency.BEFORE,transparency.DRAW,transparency.AFTER]
    require([name for name in passes if name in order]==order, "Unexplained coat/sky/transparent order")
    stamp = p["output"]
    active = p["active"]
    sky = p["depth"]==1.
    require(api in ("dx12","vulkan") and stamp.dtype==before.dtype==np.float16 and
            stamp.shape==before.shape==(*sky.shape,4) and np.isfinite(before).all() and
            np.all(before>=0) and not np.any(sky&active) and sky.any(), "Incorrect HDR capture")
    require(not p["route"][sky].any() and not p["material"][sky].any() and
            np.unique(stamp[sky],axis=0).shape[0]==1 and
            np.all(np.any(stamp[sky,:3]!=before[sky,:3],axis=-1)), "Unexpected background change")
    require(np.array_equal(before[~(active|sky)],stamp[~(active|sky)]) and
            np.array_equal(before[:,:,3],stamp[:,:,3]), "Sky pass changed a receiver or its alpha")
    # Both writes are nonnegative. For the measured Vulkan path f32tof16
    # rounds to nearest on the packed diagnostic side and the actual storage
    # image truncates. Verify direction and distance in representable values.
    stored = before[active,:3]
    recorded = stamp[active,:3]
    steps = recorded.view("<u2").astype(np.int32)-stored.view("<u2").astype(np.int32)
    require(np.all((steps==0) | ((api=="vulkan")&(steps==1))),"Unexpected binary16 store")
    if mode==0:
        # Exact raw-arm prediction. Only the multiply-add may be contracted.
        rgb = lambda k:p[k][active,:3].astype(np.float32)
        value,weight = rgb("scene"),p["weight"][active,None]
        delta = rgb("raw")-rgb("baseline")
        choices = (np.maximum(0,value+weight*delta),
                   np.maximum(0,value+weight.astype(np.float64)*delta).astype(np.float32))
        def matches(x):
            near=x.astype(np.float16)
            down=np.where(near>x,np.nextafter(near,np.float16(0.)),near)
            return (stored==down)&(recorded==(near if api=="vulkan" else down))
        require(np.all(matches(choices[0])|matches(choices[1])), "Unexplained raw shader-to-storage difference")
    return dict(skyPixels=int(sky.sum()),unchangedPixels=int((~(active|sky)).sum()),
                measured=int(active.sum()),adjacentComponents=int(np.count_nonzero(steps)),
                exactRawPredicted=mode==0)


def observations(folder,row,box,glass):
    box_record = probe.verify(folder,box)
    signals = capture.readback.read(folder)
    actual = host.routes.read(folder,row["frame"],weights_only=True)
    rb = np.rint(signals["route"]*255.).astype(np.uint8)
    require(np.array_equal(rb,actual["route"][2::4,2::4]), "Mismatched SSR and ray dispatch routes")
    fields = dict(box=box_record,receipt=placement(actual["constants"],row,box_record))
    if glass:
        stamp, planes = transparency.read(folder,row["frame"])
        receipt = capture.read(folder/"sample.json")["visualContractReceipt"]["renderExecutionReceipt"]
        passes = [name for feature in receipt["features"] for name in feature["graphPassNames"]]
        fields["skyAndStore"] = validate_surface(signals,planes["before"],stamp["backend"],row["signal"]["mode"],passes)
        fields["glass"] = stamp
    else:
        require(not (folder/"glass.json").exists() and not (folder/"glass.bin").exists(),
                "Unrequested primary glass witness")
    return fields


def inspect(root,app,pose,tick,seed,settings):
    row = capture.inspect(root,app,pose,tick,seed,settings)
    row["measured"] = observations(root/row["name"],row,settings["box"],settings["glass"])
    print("box, primary transmission",row["measured"]["receipt"],
          row["measured"].get("glass",{}).get("rgbChanged"),flush=True)
    return row


def run(tag,build,package,asset,box,view,mode,single):
    program = capture.input_files(build,package,host=host,suffix="materials")
    _,recipe,pins = program
    path = HOME/build/"result.json"
    require(recipe == evidence.bind(package,pins) and recipe["grid"] and recipe["recovery"] and
            (path.relative_to(capture.ROOT).as_posix(),pins[path]) in evidence.receipts(),
            "Unknown stage, program or material host")
    require(recipe.get("diagnosticTerm","beauty")==view and (mode=="raw" or view=="beauty"),
            "Term exports only qualify on an isolated full-budget raw arm")
    room = capture.PACKAGE
    if asset:
        evidence.bind(asset,pins)
        room,added = derived.validate(asset)
        for name,h in added.items():
            require(pins.setdefault(name,h)==h, "Incompatible derived asset pins")
    for dep in (Path(__file__).resolve(),Path(derived.__file__),Path(evidence.__file__),HERE/"views.py"):
        pins[dep] = capture.digest(dep)
    capture.verify(pins)
    kind = "fractional" if asset else "unit"
    suite = f"{kind}-{'box' if box else 'ibl'}-{mode}-{view}"
    filtered = mode=="fast"
    cases = (("fixed",120),) if not filtered else (("fixed",120),("move",120))
    plan = capture.Observations(SCHEMA,cases,capture.SEEDS[:1] if single else capture.SEEDS,inspect,
                                3 if filtered else 0,8 if filtered else 16,filtered,room)
    capture.record(tag,build,package,suite,program,plan,box=bool(box),glass=view=="beauty")


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("tag")
    cli.add_argument("--build",required=True)
    cli.add_argument("--package",required=True)
    cli.add_argument("--asset")
    cli.add_argument("--box",type=int,choices=(0,1),required=True)
    cli.add_argument("--view",choices=("beauty",*VIEWS),default="beauty")
    cli.add_argument("--mode",choices=("raw","fast"),default="raw")
    cli.add_argument("--single",action="store_true")
    run(**vars(cli.parse_args()))
