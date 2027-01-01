"""Audit the two native surface-transport quadratures and independent reference limits."""
from __future__ import annotations

import argparse
import hashlib
import json
import math
from pathlib import Path
import xml.etree.ElementTree as ET

FURNACES = (
    "white dielectric", "single-scatter white conductor", "coated white",
    "white at oblique view", "anisotropic white", "cloth", "leaf", "subsurface slab",
    "neutral fiber", "exchanged fiber widths", "fiber absorption over 80 micrometres",
    "thin sheet including discrete transmission", "solid including measured transmission",
)
ANALYTIC_CASES, SAMPLES = 46, 8192
CASE = "NativeSurfaceTransportPreservesEnergyAndAttenuation"


def require(ok, why):
    if not ok:
        raise ValueError(why)


def reference(steps=65536):
    """Normal view, roughness 0.5. Integrate GGX in cos(theta_h), outside the GPU grid.

    Reflecting about H maps to mu=2*h*h-1, dmu=4*h*dh. The visible half
    sphere begins at h=sqrt(1/2). Azimuth and PI cancel analytically.
    The reciprocal dielectric diffuse integral reserves the greater
    endpoint Fresnel. Its integrated fifth-power loss is 1/21.
    """
    lo = math.sqrt(0.5)
    dh = (1 - lo) / steps
    alpha2 = 0.5 ** 4
    metal, dielectric = [], []
    for i in range(steps):
        h = lo + (i + 0.5) * dh
        mu = 2 * h * h - 1
        smith = 2 * mu / (mu + math.sqrt(alpha2 + (1 - alpha2) * mu * mu))
        response = 2 * h * dh * smith * alpha2 / (1 - (1 - alpha2) * h * h) ** 2
        metal.append(response)
        dielectric.append(response * (0.04 + 0.96 * (1 - h) ** 5))
    specular = math.fsum(dielectric)
    return {FURNACES[0]: 0.96 * (1 - 1 / 21) + specular,
            FURNACES[1]: math.fsum(metal), FURNACES[11]: 0.96 + specular}


def parse_xml(blob, backend):
    root = ET.fromstring(blob)
    tests = root.findall(".//testcase")
    require(root.get("tests") == "1" and len(tests) == 1, "Expected exactly one optical case")
    require(all(root.get(k, "0") == "0" for k in ("failures", "disabled", "skipped", "errors")),
            "Native test was not successful")
    test, = tests
    require(test.get("classname") == backend + "Validation" and test.get("name") == CASE and
            test.get("status") == "run" and test.get("result") == "completed" and
            not any(test.find(name) is not None for name in ("failure", "error", "skipped")),
            "Missing or mismatched executed native test")
    props = {}
    for item in test.findall("properties/property"):
        key = item.attrib["name"]
        require(key not in props, "Duplicate native property")
        props[key] = item.attrib["value"]
    for key, count in (("AnalyticCases", ANALYTIC_CASES), ("Furnaces", len(FURNACES)),
                       ("DirectionsPerFurnace", SAMPLES), ("OutputRecords", ANALYTIC_CASES + len(FURNACES) * SAMPLES)):
        require(int(props[key]) == count, f"Missing {key}")
    require(props["Adapter"].strip() and props["Driver"].strip(), "Missing adapter or driver")
    energies = {}
    for index, name in enumerate(FURNACES):
        prefix = f"Furnace{index}"
        require(props[prefix + "Case"] == name, "Unexpected furnace identity")
        rgb = [float(props[prefix + f"Energy{c}"]) for c in range(3)]
        require(all(0 < x <= 1.01 for x in rgb), "Invalid furnace integral")
        energies[name] = rgb
    peak = max(max(x) for x in energies.values())
    require(peak == float(props["PeakChannelEnergy"]), "Peak energy mismatch")
    swapped = float(props["SwappedFiberL1"])
    require(math.isfinite(swapped) and 1.e-4 < swapped <= 2.02, "Missing fiber orientation response")
    return dict(adapter=props["Adapter"], driver=props["Driver"], energies=energies, peak=peak,
                swappedFiberL1=swapped, xmlSha256=hashlib.sha256(blob).hexdigest())


def compare(left, right):
    require(left["adapter"] == right["adapter"], "Compared different graphics adapters")
    # A native midpoint quadrature has 64 positive elevation bins. Use a fixed
    # error bound against an independent, substantially denser angular integral.
    target = reference()
    error = {key: max(abs(v - exact) for data in (left, right) for v in data["energies"][key])
             for key, exact in target.items()}
    require(max(error.values()) <= 0.003, f"Reference energy error: {error}")
    delta = max(abs(a - b) for name in FURNACES
                for a, b in zip(left["energies"][name], right["energies"][name], strict=True))
    require(delta <= 0.0005, f"Backend energy drift: {delta}")
    return dict(schema="RVX.SurfaceTransportIntegration.v1", passed=True, dx12=left, vulkan=right,
                analyticCases=ANALYTIC_CASES, directionsPerFurnace=SAMPLES, polarReference=target,
                absoluteError=error, maximumBackendDifference=delta,
                scope="Angular integration of the evaluated material functions only. "
                      "No scene visibility, full transport or default-path approval.")


def main():
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("--dx12", type=Path, required=True)
    args.add_argument("--vulkan", type=Path, required=True)
    args.add_argument("--output", type=Path, required=True)
    paths = args.parse_args()
    doc = compare(parse_xml(paths.dx12.read_bytes(), "DX12"), parse_xml(paths.vulkan.read_bytes(), "Vulkan"))
    with paths.output.open("x", encoding="utf-8") as stream:
        json.dump(doc, stream, indent=2, allow_nan=False)
        stream.write("\n")
    print(doc["absoluteError"], "worst backend energy difference", doc["maximumBackendDifference"])


if __name__ == "__main__":
    main()
