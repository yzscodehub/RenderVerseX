"""Offline, numeric comparison of registered display82b reference frames.

--blender identifies the local Blender 5.1 installation. No Blender executable
is launched. The two pinned OCIO resources are read in place. Only numbers,
source digests and capture identities are written. No replacement image, LUT,
graphics qualification or timing measurement is produced.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
from pathlib import Path
import re
import struct
import sys

import numpy as np


CONFIG_SHA = "7b307bf0b420ca001569b09ee4da046fee8ffd61c5ffc831418ad07a4ecbe2f9"
CUBE_SHA = "02f4d185608daa67fda01a1a48529bbc1533c8afdc826cde5c78f2eb5bb1b839"
PREFIX = "display82b"
SCENES = {"room": "authored-living-room", "station": "roadside-station",
          "gorge": "rainfall-gorge", "bistro": "bistro-showcase"}
APIS = ("dx12", "vulkan")
H, W = 1440, 2560
TILE = 65536


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def pinned(path, expected):
    require(path.is_absolute() and path.resolve(strict=True) == path and path.is_file(),
            f"Redirected or missing input {path}")
    require(isinstance(expected, str) and re.fullmatch("[0-9a-f]{64}", expected), "Invalid SHA-256")
    raw = path.read_bytes()
    require(digest(raw) == expected, f"Input changed: {path}")
    return raw


def extract_matrix(config, name):
    # Both 3x3 matrices follow the same XYZ E -> XYZ D65 adaptation, which
    # cancels when composing Rec.709 -> XYZ D65 -> FilmLight E-Gamut.
    start = config.index("    name: " + name + "\n")
    end = config.index("\n  - !<", start)
    block = config[start:end]
    numbers, = re.findall(r"!<MatrixTransform> \{matrix: \[([^\]]+)\]\}", block)
    matrix = np.asarray([float(x) for x in numbers.split(",")], dtype=np.float64).reshape(4, 4)
    require(np.isfinite(matrix).all() and np.array_equal(matrix[3], [0, 0, 0, 1]) and
            np.all(matrix[:3, 3] == 0), "Unexpected configuration matrix " + name)
    return matrix[:3, :3]


def read_cube(raw):
    lines = raw.decode("ascii").splitlines()
    rows = [row.strip() for row in lines if row.strip() and not row.lstrip().startswith("#")]
    require(rows[0].startswith("TITLE ") and rows[1:4] ==
            ["DOMAIN_MIN 0 0 0", "DOMAIN_MAX 1 1 1", "LUT_3D_SIZE 57"], "Unexpected AgX cube header")
    cube = np.loadtxt(io.StringIO("\n".join(rows[4:])), dtype=np.float64)
    require(cube.shape == (57**3, 3) and np.isfinite(cube).all(), "Invalid AgX cube lattice")
    return cube


def load_view(blender):
    exe = Path(blender).absolute()
    require(exe.is_file() and exe.name.lower() == "blender.exe" and exe.resolve(strict=True) == exe,
            "--blender must identify the local Blender 5.1 executable")
    root = exe.parent / "5.1/datafiles/colormanagement"
    config = pinned(root/"config.ocio", CONFIG_SHA).decode("utf-8-sig").replace("\r\n", "\n")
    cube = read_cube(pinned(root/"luts/AgX_Base_sRGB.cube", CUBE_SHA))
    require("name: AgX, view_transform: AgX Base Rec.1886, display_colorspace: sRGB" in config and
            "src: AgX_Base_sRGB.cube, interpolation: tetrahedral" in config, "Wrong AgX display view")
    xyz = np.linalg.inv(extract_matrix(config, "Linear Rec.709"))
    gamut = extract_matrix(config, "Linear FilmLight E-Gamut") @ xyz
    section = config.split("    name: AgX Base Rec.1886\n", 1)[1].split("\n  - !<", 1)[0]
    limits, = re.findall(r"allocation: lg2, vars: \[([^\]]+)\]", section)
    lower, upper = [float(value) for value in limits.split(",")]
    require(math.isfinite(lower) and math.isfinite(upper) and lower < upper and
            np.allclose(gamut @ np.ones(3), 1., rtol=0, atol=2e-6), "Invalid gamut or allocation")
    with exe.open("rb") as stream:
        executable_sha = hashlib.file_digest(stream, "sha256").hexdigest()
    provenance = dict(executableSha256=executable_sha, executableInvoked=False,
                      configSha256=CONFIG_SHA, cubeSha256=CUBE_SHA, grid=57, allocation=[lower, upper],
                      display="sRGB", view="AgX Base Rec.1886", input="Linear Rec.709",
                      workingSpace="Linear FilmLight E-Gamut", interpolation="tetrahedral",
                      look="none", method="Independent CPU evaluation of the pinned OCIO transform chain.")
    return dict(gamut=gamut, xyz=xyz, cube=cube, limits=(lower, upper)), provenance


def tetrahedral(rgb, cube, size):
    """IRIDAS .cube indexing has R as the innermost (fastest) coordinate."""
    require(rgb.ndim == 2 and rgb.shape[1] == 3 and np.isfinite(rgb).all() and
            size >= 2 and cube.shape == (size**3, 3), "Invalid LUT inputs")
    scaled = np.clip(rgb, 0., 1.) * (size-1)
    cell = np.minimum(scaled.astype(np.int64), size-2)
    frac = scaled-cell
    order = np.argsort(-frac, axis=1, kind="stable")
    high, mid, low = np.take_along_axis(frac, order, axis=1).T
    strides = np.array([1, size, size*size])
    origin = cell @ strides
    first = origin + strides[order[:, 0]]
    second = first + strides[order[:, 1]]
    corner = origin + int(strides.sum())
    return (cube[origin] * (1.-high)[:, None] + cube[first] * (high-mid)[:, None] +
            cube[second] * (mid-low)[:, None] + cube[corner] * low[:, None])


def display_srgb(linear):
    # OCIO ExponentWithLinearTransform uses a tangent-continuous join,
    # not the rounded IEC break/slope constants or a simple 1/2.2 exponent.
    gamma, offset = 2.4, .055
    join = offset/(gamma-1.)
    toe = ((join+offset)/(1.+offset))**gamma
    return np.where(linear <= toe, linear*(join/toe),
                    (1.+offset)*np.maximum(linear, 0.)**(1./gamma)-offset)


def agx(exposed, view):
    working = np.einsum("ij,nj->ni", view["gamut"], exposed, optimize=False)
    lo, hi = view["limits"]
    # The lg2 allocation clamps at either end of the LUT. No Rec.709-channel
    # clamp is applied before the gamut conversion.
    coords = (np.log2(np.maximum(working, 2.**lo))-lo)/(hi-lo)
    encoded = tetrahedral(coords, view["cube"], 57)
    # Inverse of the Rec.1886 display encoding. Its XYZ conversion cancels
    # with the sRGB display's XYZ -> linear Rec.709 step.
    return display_srgb(np.maximum(encoded, 0.)**2.4)


def exposure(metadata):
    words = metadata["exposureWords"]
    require(type(words) is list and len(words) == 12 and
            all(type(n) is int and 0 <= n <= 0xffffffff for n in words), "Invalid 48-byte exposure state")
    scale, pre, previous, ev, target = struct.unpack("<5f", struct.pack("<5I", *words[:5]))
    identity = words[5] | (words[6] << 32)
    config = words[8] | (words[9] << 32)
    require(all(float(np.float32(4.8506380e-11)) <= x <= 3495253.5 for x in (scale, pre, previous)) and
            all(-12. <= x <= 24. for x in (ev, target)) and words[7] == 0 and words[10] == 0 and words[11] == 1,
            "Invalid physical exposure values or flags")
    require(identity and config and type(metadata["exposureIdentity"]) is int and
            identity == metadata["exposureIdentity"], "Exposure identity mismatch")
    require(math.isclose(scale, 2.**(-ev)/1.2, rel_tol=2.e-6), "Scale differs from the adapted EV")
    return dict(scale=scale, preExposure=pre, previousPreExposure=previous, ev100=ev, target=target,
                identity=identity, config=config, mode=words[10], stateSha256=digest(struct.pack("<12I", *words)),
                ratio=float(np.float32(scale)/np.float32(pre)))


def aces22(exposed):
    x = np.asarray(exposed, dtype=np.float32)
    a, b, c, d, e = map(np.float32, (2.51, .03, 2.43, .59, .14))
    mapped = x*(a*x+b)/(x*(c*x+d)+e)
    return np.clip(mapped, 0., 1.)**(np.float32(1.)/np.float32(2.2))


def quantize(values):
    require(np.isfinite(values).all(), "Invalid display value")
    return np.rint(np.clip(values, 0., 1.)*255.).astype(np.uint8)


def lab(rgb8, xyz_matrix):
    """Both RGB8 code triples shown on the same ideal IEC sRGB D65 display."""
    c = rgb8.astype(np.float64)/255.
    linear = np.where(c <= .04045, c/12.92, ((c+.055)/1.055)**2.4)
    xyz = np.einsum("ij,nj->ni", xyz_matrix, linear, optimize=False)
    xyz /= xyz_matrix.sum(axis=1)
    t = 6./29.
    x, y, z = np.where(xyz > t**3, np.cbrt(xyz), xyz/(3*t*t)+4./29.).T
    return np.column_stack((116*y-16, 500*(x-y), 200*(y-z)))


def distribution(values):
    require(values.ndim == 1 and np.isfinite(values).all(), "Invalid distribution")
    if not len(values):
        return None
    mid, high, tail = np.percentile(values, [50, 95, 99], method="linear")
    return dict(mean=float(values.mean(dtype=np.float64)), p50=float(mid), p95=float(high),
                p99=float(tail), maximum=float(values.max()))


def compare(hdr, tone, ratio, view):
    require(hdr.ndim == 3 and hdr.shape[2] == 4 and hdr.dtype == "<f2" and
            tone.shape == (*hdr.shape[:2], 3) and tone.dtype == np.uint8 and hdr.size and
            np.isfinite(hdr).all() and np.isfinite(ratio) and ratio > 0, "Invalid display inputs")
    n = tone.shape[0]*tone.shape[1]
    observed = tone.reshape(n, 3)
    source = hdr.reshape(n, 4)
    # Keep only per-pixel measurements. Neither the alternate display nor a
    # copy of the captured scene needs to be stored in an output artifact.
    values = np.empty(n, dtype=[("y", "<f4"), ("neutral", "?"), ("referenceMiss", "u1"),
                                 ("acesError", "<f4"), ("agxError", "<f4"), ("largestDelta", "u1"),
                                 ("dl", "<f4"), ("de", "<f4"), ("originalClip", "?"), ("agxClip", "?")])
    negative_input = outside_display = 0
    for start in range(0, n, TILE):
        section = slice(start, min(start+TILE, n))
        rgb = source[section, :3].astype(np.float32) * np.float32(ratio)
        negative_input += int(np.any(rgb < 0, axis=1).sum())
        baseline = observed[section]
        codes = quantize(aces22(rgb))
        transform = agx(rgb.astype(np.float64), view)
        outside_display += int(((transform < 0.) | (transform > 1.)).any(axis=1).sum())
        alternate = quantize(transform)
        lookup = values[section]
        lookup["y"] = np.einsum("ij,j->i", rgb, np.array([.2126, .7152, .0722], dtype=np.float32))
        lookup["neutral"] = np.ptp(rgb, axis=1) <= .1*rgb.max(axis=1)
        error = np.abs(codes.astype(np.int16)-baseline)
        lookup["referenceMiss"] = error.max(axis=1)
        lookup["acesError"] = error.mean(axis=1)
        error = np.abs(alternate.astype(np.int16)-baseline)
        lookup["largestDelta"] = error.max(axis=1)
        lookup["agxError"] = error.mean(axis=1)
        diff = lab(alternate, view["xyz"])-lab(baseline, view["xyz"])
        lookup["dl"] = diff[:, 0]
        lookup["de"] = np.linalg.norm(diff, axis=1)
        lookup["originalClip"] = np.any(baseline == 255, axis=1)
        lookup["agxClip"] = np.any(alternate == 255, axis=1)
    y = values["y"]
    regions = {"all": np.ones(n, dtype=bool), "dark": y < .018, "middle": (y >= .018) & (y < 1.),
               "highlight": y >= 1., "peak": y >= 4., "lowChromaHighlight": (y >= 1.) & values["neutral"]}
    summaries = {}
    for label, mask in regions.items():
        selected = values[mask]
        summaries[label] = dict(
            pixels=len(selected), exposedY=distribution(selected["y"]),
            agxVsRecorded=dict(meanAbsRgb8=distribution(selected["agxError"]),
                               largestAbsChannel8=distribution(selected["largestDelta"]),
                               deltaE76=distribution(selected["de"]),
                               signedDeltaLStar=distribution(selected["dl"]),
                               recordedAnyChannel255=int(selected["originalClip"].sum()),
                               agxAnyChannel255=int(selected["agxClip"].sum())),
            aces22VsRecorded=dict(meanAbsRgb8=distribution(selected["acesError"]),
                                  exactPixels=int((selected["referenceMiss"] == 0).sum()),
                                  pixelsOverOneCode=int((selected["referenceMiss"] > 1).sum()),
                                  maxChannelError=int(selected["referenceMiss"].max()) if len(selected) else None))
    require(sum(summaries[name]["pixels"] for name in ("dark", "middle", "highlight")) == n,
            "Non-exhaustive exposure regions")
    return dict(pixels=n, negativeInputPixels=negative_input, agxOutsideDisplayRange=outside_display,
                acesWithinOneCode=bool(np.all(values["referenceMiss"] <= 1)), regions=summaries)


def frame_inputs(state, report, meta, pins, nick, api):
    # replay() validates the full registered command, product and original
    # capture. Repeat the joins that protect this independent reader.
    frame = state["frame"]
    name = SCENES[nick]
    require(type(frame) is int and frame > 0 and report["pass"] is True and
            report["sampleName"] == name and report["requestedBackend"] == report["backend"] == api and
            type(report["presentedFrameSequence"]) is int and type(report["submittedFrameSequence"]) is int and
            report["submittedFrameSequence"] == report["presentedFrameSequence"] == frame and
            type(state["frameIdentity"]["frameSequence"]) is int and state["frameIdentity"]["frameSequence"] == frame and
            (report["width"], report["height"]) == (W, H), "Not the same successful presentation")
    require(meta == state["metadata"] and meta["schema"] == "RVX.DisplayReadback.v1" and
            type(meta["frameSequence"]) is int and meta["frameSequence"] == frame and
            type(meta["requestId"]) is int and meta["requestId"] == 1 and
            (meta["width"], meta["height"]) == (W, H) and meta["mode"] == "reference" and
            meta["operator"] == "aces" and meta["exposureMode"] == "manual-ev100" and
            type(meta["gamma"]) in (int, float) and math.isclose(meta["gamma"], 2.2, abs_tol=1e-6) and
            type(meta["localStrength"]) in (int, float) and meta["localStrength"] == 0 and
            type(meta["coneGains"]) is list and len(meta["coneGains"]) == 3 and
            all(type(x) in (int, float) and x == 0 for x in meta["coneGains"]) and
            meta["outputFormat"] in ("bgra8-unorm", "rgba8-unorm") and
            meta["hdrSha256"] == pins["hdr"] and meta["toneSha256"] == pins["tone"],
            "Reference view or raw plane identity mismatch")
    decoded = exposure(meta)
    for key, value in decoded.items():
        if key != "ratio":
            require(type(value) is type(state["exposure"][key]) and value == state["exposure"][key],
                    f"Raw exposure differs from the registered {key}")
    return decoded


def capture(response, ledger, product, nick, api, view):
    import matrix

    tag = f"{PREFIX}-{nick}-reference-{api}"
    receipt_path = response.LAB / (tag + ".json")
    # replay checks task, command, resolved path, hash and exact report identity.
    # It also permits a registered, complete sample whose ACES check failed.
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    proof, = (p for p in feature["evidence"] if p["verificationId"] == tag)
    receipt_hash = matrix.checksum(proof["artifactSha256"], tag)
    state = response.replay(ledger, PREFIX, nick, "reference", api, product)
    name = SCENES[nick]
    require((state["runId"], state["scene"], state["mode"], state["backend"]) ==
            (tag, name, "reference", api), "Mixed display reference generation")
    stem = name + "-deferred"
    folder = response.scene.CAPTURES/tag
    filenames = {"meta": stem+"-display.json", "hdr": stem+"-display.hdr16", "tone": stem+"-display.tone8",
                 "report": stem+".json", "presented": stem+".ppm"}
    pins = {role: state["files"][path] for role, path in filenames.items()}
    report = matrix.parse(pinned(folder/filenames["report"], pins["report"]))
    metadata = matrix.parse(pinned(folder/filenames["meta"], pins["meta"]))
    decoded = frame_inputs(state, report, metadata, pins, nick, api)
    hdr, tone = response.raw_buffers(folder, stem, metadata)
    require(hdr.shape == (H, W, 4) and tone.shape == (H, W, 3), "Wrong native extent")
    result = compare(hdr, tone, decoded["ratio"], view)
    for role, filename in filenames.items():
        pinned(folder/filename, pins[role])
    pinned(receipt_path, receipt_hash)
    return dict(scene=name, backend=api, launch=tag, launchSha256=receipt_hash, files=pins,
                registeredSampleControl=state["sampled"], registeredExitCode=proof["exitCode"],
                frameSequence=state["frame"], submitted=report["submittedFrameSequence"],
                presented=report["presentedFrameSequence"], frameIdentity=state["frameIdentity"], viewIdentity=state["view"],
                requestId=metadata["requestId"], outputFormat=metadata["outputFormat"],
                exposure=decoded, exposureWords=metadata["exposureWords"], measurements=result)


def collect(prefix, blender):
    # This import is deliberately lazy. Numeric test vectors run without
    # launching a renderer or needing any scene or product archive.
    import display_response as response
    import matrix

    require(prefix == PREFIX and response.NAMES == SCENES, "Unexpected source generation or scene set")
    view, provenance = load_view(blender)
    raw = matrix.checked_bytes(response.scene.ROOT/"feature_list.json")
    ledger = matrix.parse(raw)
    product = response.product(ledger, prefix, live=False)
    rows = [capture(response, ledger, product, nick, api, view) for api in APIS for nick in SCENES]
    require(len({(row["backend"], row["scene"]) for row in rows}) == 8, "Incomplete display matrix")
    passed_control = all(row["measurements"]["acesWithinOneCode"] and
                         row["registeredSampleControl"]["passed"] for row in rows)
    return dict(schema="RVX.OfflineDisplayReference.v1", prefix=prefix, evidenceComplete=True,
                passed=passed_control, allAcesControlsWithinOneCode=passed_control,
                diagnosticOnly=True, ledgerSha256=digest(raw), product=product,
                scope="The pass flag refers only to the recorded sample and full-frame ACES controls. "
                      "AgX differences have no pass threshold. Neither curve has been visually qualified. "
                      "AgX was evaluated offline, without engine integration or performance measurement.",
                rendererAgX=False, visualApproval=False, performanceQualification=False,
                reference=provenance, encoding=dict(
                    source="Pre-exposed linear Rec.709 RGB from the physical RGBA16F tone input times E/P.",
                    observed="Immediate same-frame tone RGB8, converted from the recorded physical channel order.",
                    control="Per-channel ACES approximation with display power 1/2.2, float32 and nearest-even RGB8. "
                            "The CPU uses corresponding texels. Sampling, GPU math and UNORM rounding can differ.",
                    alternate="FilmLight E-Gamut, log2 allocation, AgX cube, Rec.1886 decode, "
                              "OCIO tangent-continuous sRGB encoding, clamped and rounded to nearest-even RGB8.",
                    deltaE="CIE76, same ideal sRGB display and D65 white for both RGB8 outputs. "
                           "Signed lightness is alternate minus recorded. Percentiles use linear interpolation."),
                regions=dict(y="Rec.709 0.2126 R + 0.7152 G + 0.0722 B after E/P.",
                             dark="Y < 0.018", middle="0.018 <= Y < 1", highlight="Y >= 1",
                             peak="Y >= 4", lowChromaHighlight="Y >= 1 and peak-to-peak RGB <= 10% of max RGB.",
                             note="Peak and low-chroma regions overlap highlights. No separate specular pass "
                                  "was captured. These regions cannot establish reflection or light source."),
                captures=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix", required=True, choices=[PREFIX])
    parser.add_argument("--blender", required=True, type=Path, help="installation anchor, never executed")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        require(not args.output.exists(), "Choose a fresh result path")
        result = collect(args.prefix, args.blender)
        content = json.dumps(result, indent=2, allow_nan=False) + "\n"
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with args.output.open("x", encoding="utf-8") as out:
            out.write(content)
    except (ValueError, RuntimeError, TypeError, KeyError, IndexError, AttributeError, ImportError,
            OverflowError, OSError, struct.error, np.linalg.LinAlgError, FloatingPointError) as error:
        print("Offline display comparison failed:", error, file=sys.stderr)
        return 1
    print("Evaluated", len(result["captures"]), "captures. ACES controls within 1 RGB8 code:",
          result["allAcesControlsWithinOneCode"])
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
