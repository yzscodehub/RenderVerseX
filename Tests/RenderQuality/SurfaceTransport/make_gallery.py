"""Export a self-contained material comparison from registered historical captures."""
import argparse
import base64
import hashlib
from io import BytesIO
import json
import math
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "Scripts"))
from render_evidence import load_index

import xml.etree.ElementTree as ET

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
APIS = ("dx12", "vulkan")
SIZE = (2560, 1440)
HEADER = b"P6\n2560 1440\n255\n"
MATERIALS = ("Base", "Clearcoat", "Thin", "Anisotropy", "Cloth", "Leaf", "Subsurface", "Fiber")
GROUPS = {
    "materials": ("surface-stable-clip-v2", "surface-stable-clip-v3"),
    "pattern": ("surface-stable-pattern-v2", "surface-stable-pattern-v3"),
    "near": ("surface-near-app", "surface-stable-near"),
    "repair": ("surface-lab-v3", "surface-clip-v3"),
}
CHECKS = {
    "materials": ("surface-stable-clip-check",) * 2,
    "pattern": ("surface-stable-pattern-check",) * 2,
    "near": ("transport-near-refraction", "transport-precision-near-refraction"),
    "repair": ("surface-lab-check", "surface-clip-check"),
}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def expect(row, **fields):
    for name, value in fields.items():
        require(type(row[name]) is type(value) and row[name] == value, f"Unexpected {name}")


class Archive:
    def __init__(self, root):
        self.root = root.absolute()
        require(self.root.resolve(strict=True) == self.root == ROOT / "build/RVXBatch01", "Unexpected evidence root")
        feature = load_index(ROOT)
        self.entries = feature["evidence"]
        self.plans = feature["verification"]
        self.pins = {}

    def registered(self, relative):
        path = self.root / relative
        key = path.relative_to(ROOT).as_posix()
        entry, = [e for e in self.entries if e.get("artifact") == key]
        plan, = [v for v in self.plans if v["id"] == entry["verificationId"]]
        expect(plan, expectedArtifact=key)
        expect(entry, result="passed", exitCode=0, command=plan["command"])
        digest = entry["artifactSha256"].lower()
        require(self.pins.setdefault(relative, digest) == digest, "Mixed evidence receipts")
        return self.checked(path, digest)

    @staticmethod
    def checked(path, digest):
        require(path.is_file() and path.resolve(strict=True) == path, f"Missing or redirected {path}")
        raw = path.read_bytes()
        require(sha(raw) == digest.lower(), f"Changed artifact {path}")
        return raw

    def report(self, name):
        return json.loads(self.registered(name + ".json"))

    def capture(self, tag, api, evidence, refraction=None):
        path = self.root / tag / api
        stage = self.report(tag + "/stage")
        receipt = self.report(f"{tag}/{api}/receipt")
        arm = "v2" if tag.endswith("-v2") else "v3"
        expect(stage, schema="RVX.SurfaceLab.Stage.v1", passed=True)
        expect(stage["product"], arm=arm)
        stage_hash = self.pins[tag + "/stage.json"]
        expect(receipt, schema="RVX.SurfaceTransport.Run.v1", backend=api, exitCode=0, stageSha256=stage_hash)
        artifacts = receipt["artifacts"]
        require(set(artifacts) == {"sample.json", "native.json", "host.log", "frame.ppm"}, "Unbound run")
        files = {name: self.checked(path / name, digest) for name, digest in artifacts.items()}
        sample = json.loads(files["sample.json"])
        native = json.loads(files["native.json"])
        expect(native, available=True, readComplete=True, passed=True, warningCount=0, errorCount=0,
               corruptionCount=0, messageCount=0)
        expect(native, **({"debugLayerEnabled": True} if api == "dx12" else
                          {"validationEnabled": True, "messengerCreated": True}))
        frame = sample["presentedFrameSequence"]
        require(type(frame) is int and frame >= 120, "Missing physical presentation")
        expect(sample, schemaId="RVX.SampleReport", sampleName="model-viewer", width=SIZE[0], height=SIZE[1],
               backend=api, requestedBackend=api, quality="high", requestedRenderPath="direct",
               actualRenderPath="direct", submittedFrameSequence=frame, validationRunId=f"{tag}-{api}",
               screenshotPath=str(path / "frame.ppm"), fallbackReasons=[], **{"pass": True})
        view = sample["visualContractReceipt"]
        expect(view, captureTick=120, fixedTimeNumerator=1, fixedTimeDenominator=60, deterministicSeed=1008,
               cameraBookmarkId="hero", satisfied=True, captureCarryingFrameSequence=frame,
               observedPipeline="forward-plus", manifestContentSha256=stage["manifestSha256"])
        execution = view["renderExecutionReceipt"]
        expect(execution, available=True, executionSucceeded=True, presented=True, succeeded=True,
               graphComposed=True, backend=api, resolvedRecipe="forward-plus")
        expect(execution["build"], sourceCommit=stage["commit"], preset="win_x64_release")
        expect(execution["frameIdentity"], frameSequence=frame, sceneRevision=view["captureSceneRevision"],
               configurationRevision=view["captureConfigurationRevision"], surfaceGeneration=view["captureSurfaceGeneration"])
        expect(execution["viewIdentity"], role="main", cameraEntityPacked=view["captureCameraEntityPacked"],
               sceneRuntimeId=view["captureSceneRuntimeId"])
        diagnostics = sample["renderDiagnostics"]
        expect(diagnostics, completedPresentedFrameSequence=frame, renderPolicyExecutedTier="Direct",
               nativeValidationEnabled=True, nativeValidationAvailable=True, nativeValidationReadComplete=True,
               nativeValidationWarningCount=0, nativeValidationErrorCount=0, nativeValidationCorruptionCount=0,
               opaqueExecutedDrawCount=evidence["opaqueDraws"], transparentExecutedDrawCount=evidence["transparentDraws"])
        expect(evidence, arm=arm, backend=api, frame=frame, logSha256=artifacts["host.log"],
               nativeSha256=artifacts["native.json"], sampleSha256=artifacts["sample.json"],
               imageSha256=artifacts["frame.ppm"])
        if "stageSha256" in evidence:
            expect(evidence, stageSha256=stage_hash)
        receipt_hash = self.pins[f"{tag}/{api}/receipt.json"]
        if refraction is not None:
            expect(refraction, stageSha256=stage_hash, fixtureSha256=stage["product"]["fixtureSha256"],
                   meshSha256=stage["product"]["meshSha256"], modelSha256=stage["product"]["modelSha256"])
            # The comparison adds a stage digest already bound at report level
            # by the independent refraction measurement.
            expect(refraction["runs"][api], receiptSha256=receipt_hash, frameIdentity=execution["frameIdentity"],
                   viewIdentity=execution["viewIdentity"],
                   evidence={k:v for k,v in evidence.items() if k != "stageSha256"})
        # Historical shader inventories have since changed. The registered stage,
        # run and comparison bind their original bytes; never inspect today's cook.
        raw = files["frame.ppm"]
        require(raw.startswith(HEADER) and len(raw) == len(HEADER) + 3*SIZE[0]*SIZE[1], "Invalid native P6")
        rgb = raw[len(HEADER):]
        packed = BytesIO()
        Image.frombytes("RGB", SIZE, rgb).save(packed, "PNG", compress_level=4)
        png = packed.getvalue()
        with Image.open(BytesIO(png)) as restored:
            require(restored.size == SIZE and restored.mode == "RGB" and restored.tobytes() == rgb,
                    "Lossless PNG verification failed")
        image = dict(tag=tag, frame=frame, arm=arm, sha=artifacts["frame.ppm"], pngSha=sha(png),
                     receipt=receipt_hash, stage=stage_hash, commit=stage["commit"], date=receipt["start"][:10],
                     shaderReceipt=stage["shaders"][api]["receiptSha256"], opaque=evidence["opaqueDraws"],
                     transparent=evidence["transparentDraws"], source=base64.b64encode(png).decode("ascii"))
        return image, np.frombuffer(rgb, dtype=np.uint8).reshape(1440, 2560, 3), stage


def differences(a, b):
    delta = np.abs(a.astype(np.int16) - b)
    return dict(pixelCount=SIZE[0]*SIZE[1], differentPixels=int(np.any(delta != 0, axis=2).sum()),
                meanAbsoluteChannelError=float(delta.mean()), peakAbsoluteChannelError=int(delta.max()))


def controls(archive, api):
    label = "dx" if api == "dx12" else "vk"
    root = ET.fromstring(archive.registered(f"transport-precision-{label}-metrics.xml"))
    case, = root.findall("testsuite/testcase")
    require(root.get("failures") == root.get("errors") == "0" and
            case.get("name") == "NativeSolidVolumeUsesMeasuredExits" and case.get("result") == "completed" and
            case.get("classname") == ("DX12Validation" if label == "dx" else "VulkanValidation"),
            "Unqualified native exit measurements")
    return {p.get("name"): p.get("value") for p in case.findall("properties/property")}


def glass_rows(run):
    return [dict(node=x["node"], thickness=x["thicknessMm"], pixels=x["pixels"], box=x["pixelBounds"],
                 status=x["status"], rms=x["rmsCode"], corr=x["correlations"]["snell"],
                 lead=x["lead"], shift=x["medianDisplacementPixels"], quadrants=x["quadrantWins"])
            for x in run["glass"]]


def collect(archive):
    checks = {n: archive.report(n) for n in sorted({n for pair in CHECKS.values() for n in pair})}
    pattern = archive.report("transport-stable-refraction")
    native = archive.report("transport-native-compare")
    expect(native, passed=True, schema="RVX.SurfaceTransportIntegration.v1")
    specimen = archive.report("surface-fixture/fixture")
    require(tuple(x["name"] for x in specimen["materials"][:8]) == MATERIALS, "Changed material locations")
    scale = SIZE[1] / (2 * 1.05 * math.tan(math.pi/8))
    centers = [[round(1280 + scale*x["center"][0]), round(720 - scale*x["center"][1])]
               for x in specimen["materials"][:8]]
    for n, doc in checks.items():
        if n.startswith("surface-"):
            expect(doc, schema="RVX.SurfaceLab.Comparison.v1", passed=True,
                   evidenceComplete=True, visualApproval=False)
    old, new = (checks[n] for n in CHECKS["near"])
    for doc in (old, new, pattern):
        expect(doc, auditComplete=True)
    expect(old, passed=False, jointStatusByNode={"14":"insufficientEvidence","15":"supported","16":"supported"})
    expect(new, passed=True, jointStatusByNode={"14":"supported","15":"supported","16":"supported"})
    expect(pattern, passed=False, jointStatusByNode={str(i):"unresolved" if i < 11 else "supported"
                                                   for i in (8, 9, 10, 11, 14)})
    require(old["criteria"] == new["criteria"] == pattern["criteria"], "Changed refraction gates")
    groups = {}
    for group, tags in GROUPS.items():
        reports = [checks[name] for name in CHECKS[group]]
        groups[group] = {}
        # Retain just the current pair of raw arrays for the API delta audit.
        previous = []
        for api in APIS:
            frames, pixels, details = [], [], []
            for side, (tag, doc) in enumerate(zip(tags, reports, strict=True)):
                proof = doc if group == "near" else pattern if group == "pattern" and side == 1 else None
                if group == "near":
                    evidence = doc["runs"][api]["evidence"]
                else:
                    arm = "v2" if tag.endswith("-v2") else "v3"
                    evidence, = (e for e in doc["observations"] if e["backend"] == api and e["arm"] == arm)
                image, rgb, stage = archive.capture(tag, api, evidence, proof)
                expect(stage["camera"], id="hero", position=[0,0,1.05], target=[0,0,0], verticalFieldOfViewDegrees=45.0)
                frames.append(image)
                pixels.append(rgb)
                if group == "near":
                    details.append(glass_rows(doc["runs"][api]))
                else:
                    arm = image["arm"]
                    for x in doc["glass"][arm].values():
                        px, py = x["centerPixel"]
                        require(rgb[py, px].tolist() == x[api+"CenterRGB"], "Source pixel identity changed")
                    details.append([dict(name=k, pos=x["centerPixel"], black=x["center"][api]["nearBlackPixels"],
                                         size=x["center"]["pixelCount"]) for k,x in doc["glass"][arm].items()])
            delta = differences(*pixels)
            if group in ("materials", "pattern"):
                expect(reports[0]["armDeltas"][api], **delta)
            if api == "vulkan":
                for side, doc in enumerate(reports):
                    if group != "near":
                        expect(doc["backendDeltas"][frames[side]["arm"]], **differences(previous[side], pixels[side]))
            else:
                previous = pixels
            groups[group][api] = dict(images=frames, delta=delta, details=details,
                optics=glass_rows(pattern["runs"][api]) if group == "pattern" else [],
                cross=[doc["backendDeltas"][frame["arm"]] for doc, frame in zip(reports, frames)]
                      if group != "near" else [])
    return dict(groups=groups, centers=centers, native=native, criteria=new["criteria"],
                flags=[checks[n]["obviousGlassMismatches"]["v3"] for n in CHECKS["repair"]],
                controls={api:controls(archive, api) for api in APIS}, pins=archive.pins)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    archive = Archive(args.root)
    data = collect(archive)
    template = (HERE / "optics.in.html").read_text(encoding="utf-8")
    require(template.count("__OPTICS__") == 1, "Missing or duplicate viewer data")
    payload = json.dumps(data, ensure_ascii=False, allow_nan=False, separators=(",", ":")).replace("<", r"\u003c")
    document = template.replace("__OPTICS__", payload)
    require(args.output.suffix.lower() == ".html", "Expected an HTML file")
    with args.output.open("x", encoding="utf-8", newline="\n") as out:
        out.write(document)
    print(f"Verified {len(archive.pins)} registered artifacts, 16 lossless PNGs and eight frame pairs. {args.output}")


if __name__ == "__main__":
    main()
