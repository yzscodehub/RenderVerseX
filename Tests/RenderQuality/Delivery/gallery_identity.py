"""Authenticate the signed transport04 -> gallery56 catalog transition without changing legacy proofs."""
import argparse
import copy
import json
from pathlib import Path
import sys

import history_parity as history
import matrix
from matrix import checked_bytes, checksum, digest, expect, parse, require
import scene_transport as scene
import transport_cost

LAB = scene.ROOT / "build/RVXBatch01"
PROGRAM = f"& '{Path(sys.executable).as_posix()}' -B -X utf8 Tests/RenderQuality/Delivery/"
PREFIX = "gallery56"
LABEL = PREFIX+"-identity"
HERO = PREFIX+"-hero-r2"
NORTH = "roadside-station"
GORGE = "rainfall-gorge"
OLD = "ad39a8ddfc0f945edc7654ef1818e8890d7d1d72ee5d89e00a245f1b7e1758dc"
NEW = "878e405967ddbb78dcc9f663f5bd4afad18771d1e65bd2251e18e31df1b16d7d"
SCHEDULES = {"bistro-showcase":([24,120], [24,120,420,620]), NORTH:([120,360,480,900], [120,360,401,480,551,900])}
ARCHIVES = {"transport04":("scene-transport-cost-archive",307),
            "timevis56end":("timevis56end-input-archive",353), PREFIX:(PREFIX+"-input-archive",353)}


REPAIRED = "gallery56b"
BANDED = "gallery56c"
RECOVERED = "gallery56d"
RELEASES = (PREFIX, REPAIRED, BANDED, RECOVERED)


def is_gallery(prefix):
    return prefix in RELEASES


def proof_label(prefix):
    require(is_gallery(prefix), "Unknown registered gallery")
    return prefix+"-identity"


def hero_name(prefix):
    return prefix+("-hero-r2" if is_gallery(prefix) else "-hero")


def hero_runs(prefix):
    require(is_gallery(prefix), "Unknown Hero gallery")
    return [f"{prefix}-capture-{role}-{api}" for role in ("realtime","cinematic") for api in scene.APIS]


def proof_command(prefix):
    label = proof_label(prefix)
    return PROGRAM+f"gallery_identity.py --prefix {prefix} --output build/RVXBatch01/{label}.json"


def check_ordinary_log(text):
    require("RVX_GI_LOBE_BOUNDS" not in text, "Unexpected four-sample lobe telemetry")
    require(scene.BAND_TAG not in text, "Unexpected band telemetry in an ordinary run")


def locked(ledger, label, path, expected_command):
    feature, = (f for f in ledger["features"] if f["id"]=="gfx-24")
    item, = (t for t in feature["verification"] if t["id"]==label)
    proof, = (r for r in feature["evidence"] if r["verificationId"]==label)
    expect(item, required=True, command=expected_command, expectedArtifact=path.relative_to(scene.ROOT).as_posix())
    expect(proof, command=expected_command, artifact=item["expectedArtifact"], result="passed", exitCode=0)
    raw = checked_bytes(path, history.registered_hash(path, ledger, label))
    return parse(raw), digest(raw)


def canonical(doc):
    return json.dumps(doc, ensure_ascii=False, sort_keys=True, allow_nan=False, separators=(",",":"))


def verify_changes(earlier, current, gorge):
    """The first three scenes keep their order, followed by the existing Gorge entry."""
    expected = copy.deepcopy(earlier)
    original = expected["samples"]
    require(len(original)==len({k["id"] for k in original}) and len(original)>=3 and
            [k["id"] for k in original[:3]]==["bistro-showcase","authored-living-room",NORTH] and
            not any(r["id"]==GORGE for r in original), "Wrong transport generation")
    for name,(old,new) in SCHEDULES.items():
        sample, = (row for row in original if row["id"]==name)
        expect(sample, captureTicks=old)
        sample["captureTicks"] = new
    extra, = (r for r in gorge["samples"] if r["id"]==GORGE)
    original.insert(3,extra)
    require(canonical(expected)==canonical(current), "Change beyond two capture schedules and the existing Gorge record")
    return dict(extendedTicks={name:sorted(set(after)-set(before)) for name,(before,after) in SCHEDULES.items()},
                insertedSample=GORGE, keptSamples=len(original)-1)


def seal(old_files, restored, gallery, manifest, assets):
    require(len(restored)==len(gallery)==353 and gallery==restored,
            "Gallery differs from the restored ordinary host")
    require(len(old_files)==307 and len(assets)==8 and manifest in assets, "Wrong transport assets")
    changed = {key for key in assets if old_files[key]!=gallery[key]}
    require(changed=={manifest} and (old_files[manifest],gallery[manifest])==(OLD,NEW),
            "Unexpected changed catalog or manifest")
    return {key:gallery[key] for key in sorted(assets)}


def inspect(ledger):
    original, pin = history.registered_matrix(LAB/"matrix.json", ledger)
    roots, indexes, files = {}, {}, {}
    for prefix,(label,count) in ARCHIVES.items():
        index = LAB/(prefix+"-inputs/index.json")
        cmd = PROGRAM+"transport_cost.py --prefix "+prefix+" --archive --output "+index.relative_to(scene.ROOT).as_posix()
        doc, indexes[prefix] = locked(ledger,label,index,cmd)
        expect(doc, schema="RVX.SceneTransportCostInputs.v1", prefix=prefix)
        files[prefix] = doc["files"]
        require(len(files[prefix])==count, "Missed or unexpected archival input in "+prefix)
        roots[prefix] = transport_cost.replay_root(prefix,label,ledger)
    # Construct a separate view. Never mutate the old baseline or reinterpret
    # an older timing receipt as having been produced by the new manifest.
    current = copy.deepcopy(original)
    current["catalogs"][NORTH]["manifestSha256"] = NEW.upper()
    assets, paths = set(), {}
    for name,package in matrix.PACKAGES.items():
        root = scene.BIN/"Assets"/package
        old = original["catalogs"][name]
        expect(old, root=str(root), path=str(root/"catalog.json"), manifest=str(root/"renderverse-samples.json"))
        for key,field in (("path","sha256"),("manifest","manifestSha256")):
            path = Path(old[key])
            relative = path.relative_to(scene.BUILD).as_posix()
            paths[name,key] = relative
            assets.add(relative)
            require(files["transport04"][relative]==checksum(old[field],key) and
                    files[PREFIX][relative]==checksum(current["catalogs"][name][field],key), "Unbound scene input")
            checked_bytes(path, files[PREFIX][relative])
    station = paths[NORTH,"manifest"]
    verified = seal(files["transport04"],files["timevis56end"],files[PREFIX],station,assets)
    def read(prefix,name):
        path = paths[name,"manifest"]
        return parse(checked_bytes(roots[prefix]/path,files[prefix][path]))
    delta = verify_changes(read("transport04",NORTH),read(PREFIX,NORTH),read(PREFIX,GORGE))
    for name in matrix.PACKAGES:
        for prefix in ("transport04",PREFIX):
            doc = read(prefix,name)
            spec, = (r for r in doc["samples"] if r["id"]==name)
            require(120 in spec["captureTicks"] and matrix.read_fixed_time(doc,name)==original["fixedTimes"][name],
                    "Missing fixed Hero capture or changed seed "+name)
            camera, = (c for c in spec["cameraBookmarks"] if c["id"]=="hero")
            require(camera["id"]=="hero","Missing camera")
    result = dict(schema="RVX.GalleryCatalogTransition.v1",prefix=PREFIX,baselineSha256=pin,
                  sourceCommit=original["sourceCommit"],archives=indexes,stationBefore=OLD,stationAfter=NEW,
                  delta=delta,catalogFiles=verified,unchangedHostInputs=353,checkedCaptures=False,
                  performanceQualification=False,visualApproval=False,evidenceComplete=True,passed=True,errors=[])
    return current,result


def checked_identity(ledger, prefix):
    label = proof_label(prefix)
    return locked(ledger, label, LAB/(label+".json"), proof_command(prefix))


def bind_repaired(before, after, assets, pair, archive_pins):
    """Bind catalogs to the same two archives used by the program-level proof.

    The host changes. Re-cooking may change the container and fixture receipt.
    gallery_host_pair checks individual loader requests, ABI and actual code.
    """
    exe = scene.EXE.relative_to(scene.BUILD).as_posix()
    require(len(before) == len(after) == 353 and before.keys() == after.keys(),
            "Changed gallery archive layout")
    require(len(assets) == 8 and set(assets) == {p for p in before if p.startswith("Samples/") and p != exe},
            "Unexpected gallery catalog set")
    require(all(before[p] == after[p] == pin for p, pin in assets.items()), "Changed gallery catalog or manifest")
    require(before[exe] != after[exe], "Expected a distinct repaired host")
    expect(pair, schema="RVX.GalleryHostPair.v1", prefix=REPAIRED, baseline=PREFIX,
           programsEqual=True, manifestsEqual=True, passed=True, evidenceComplete=True,
           errors=[], visualApproval=False, performanceQualification=False)
    require(set(pair["archives"]) == {PREFIX, REPAIRED}, "Wrong host-pair generations")
    for name, files in ((PREFIX, before), (REPAIRED, after)):
        entry = pair["archives"][name]
        require(checksum(entry["archiveSha256"], name) == archive_pins[name] and
                checksum(entry["hostSha256"], name) == files[exe], "Host-pair archive mismatch: "+name)
    return {name:files[exe] for name, files in ((PREFIX,before),(REPAIRED,after))}


def repaired(ledger):
    import gallery_host_pair

    # The original 307 -> 353 -> 353 transition must still replay in full.
    baseline, old = inspect(ledger)
    proof, old_pin = checked_identity(ledger, PREFIX)
    require(canonical(proof) == canonical(old), "Original gallery catalog proof changed")
    label = REPAIRED+"-host-pair"
    pair, pair_pin = locked(ledger, label, LAB/(label+".json"),
        PROGRAM+f"gallery_host_pair.py --prefix {REPAIRED} --output build/RVXBatch01/{label}.json")
    require(canonical(pair) == canonical(gallery_host_pair.inspect(ledger)), "Changed gallery host-pair proof")
    archives = dict(old["archives"])
    path = LAB/(REPAIRED+"-inputs/index.json")
    name = REPAIRED+"-input-archive"
    doc, archives[REPAIRED] = locked(ledger, name, path,
        PROGRAM+f"transport_cost.py --prefix {REPAIRED} --archive --output "+path.relative_to(scene.ROOT).as_posix())
    expect(doc, schema="RVX.SceneTransportCostInputs.v1", prefix=REPAIRED)
    root = transport_cost.replay_root(REPAIRED, name, ledger)
    require(root == path.parent, "Unbound repaired input root")
    before = parse(checked_bytes(LAB/(PREFIX+"-inputs/index.json"),archives[PREFIX]))["files"]
    hosts = bind_repaired(before, doc["files"], old["catalogFiles"], pair, archives)
    for relative, pin in old["catalogFiles"].items():
        checked_bytes(root/relative, pin)
        checked_bytes(scene.BUILD/relative, pin)
    result = dict(schema="RVX.GalleryCatalogTransition.v2", prefix=REPAIRED,
                  baselineSha256=old["baselineSha256"], sourceCommit=old["sourceCommit"],
                  archives=archives, priorCatalogProofSha256=old_pin, hostPairSha256=pair_pin,
                  hosts=hosts, stationBefore=OLD, stationAfter=NEW, delta=old["delta"],
                  catalogFiles=old["catalogFiles"], checkedCaptures=False,
                  performanceQualification=False, visualApproval=False, evidenceComplete=True, passed=True, errors=[])
    return baseline, result


def bind_banded(files, prior, pair, archive_pin):
    assets, previous_hosts = prior["catalogFiles"], prior["hosts"]
    require(len(files) == 353 and len(assets) == 8 and
            all(files[key] == pin for key,pin in assets.items()), "Changed banded gallery catalogs")
    exe = scene.EXE.relative_to(scene.BUILD).as_posix()
    host = checksum(files[exe], "banded executable")
    require(set(previous_hosts) == {PREFIX, REPAIRED} and host not in previous_hosts.values(),
            "Expected a distinct banded executable")
    expect(pair, schema="RVX.GalleryHostPair.v2", prefix=BANDED, baseline=PREFIX,
           priorHostPairSha256=prior["hostPairSha256"], catalogFiles=assets, manifestsEqual=True,
           programsEqual=False, evidenceComplete=True, passed=True, errors=[],
           visualApproval=False, performanceQualification=False)
    require(set(pair["archives"]) == {PREFIX, REPAIRED, BANDED}, "Wrong banded host-pair generations")
    for previous, sha256 in previous_hosts.items():
        expect(pair["archives"][previous], hostSha256=sha256, archiveSha256=prior["archives"][previous],
               inputCount=353)
    expect(pair["archives"][BANDED], hostSha256=host, archiveSha256=archive_pin, inputCount=353,
           programsSha256=pair["bandProgramsSha256"])
    return dict(previous_hosts, **{BANDED:host})


def banded(ledger):
    import gallery_host_pair

    baseline, previous = repaired(ledger)
    original, prior_pin = checked_identity(ledger, REPAIRED)
    require(canonical(original) == canonical(previous), "Changed repaired gallery catalog proof")
    label = gallery_host_pair.pair_label(BANDED)
    pair, pair_pin = locked(ledger, label, LAB/(label+".json"),
        PROGRAM+f"gallery_host_pair.py --prefix {BANDED} --output build/RVXBatch01/{label}.json")
    require(canonical(pair) == canonical(gallery_host_pair.inspect_banded(ledger)), "Changed banded host-pair proof")
    path = LAB/(BANDED+"-inputs/index.json")
    name = BANDED+"-input-archive"
    doc, archive_pin = locked(ledger, name, path,
        PROGRAM+f"transport_cost.py --prefix {BANDED} --archive --output "+path.relative_to(scene.ROOT).as_posix())
    expect(doc, schema="RVX.SceneTransportCostInputs.v1", prefix=BANDED)
    root = transport_cost.replay_root(BANDED, name, ledger)
    require(root == path.parent, "Unbound banded input root")
    hosts = bind_banded(doc["files"], previous, pair, archive_pin)
    for relative, pin in previous["catalogFiles"].items():
        checked_bytes(root/relative, pin)
        checked_bytes(scene.BUILD/relative, pin)
    result = dict(previous, schema="RVX.GalleryCatalogTransition.v3", prefix=BANDED,
                  archives=dict(previous["archives"], **{BANDED:archive_pin}), hosts=hosts,
                  priorCatalogProofSha256=prior_pin, hostPairSha256=pair_pin,
                  bandProgramsSha256=pair["bandProgramsSha256"])
    return baseline, result


def bind_recovered(before, after, prior, pair, archive_pin):
    exe = transport_cost.assert_host_only_transition(before,after)
    host = checksum(after[exe], "recovered executable")
    previous_hosts = prior["hosts"]
    assets = prior["catalogFiles"]
    require(set(previous_hosts) == {PREFIX,REPAIRED,BANDED} and host not in previous_hosts.values() and
            checksum(before[exe],"banded executable") == previous_hosts[BANDED],
            "Expected a distinct recovery executable")
    require(len(assets) == 8 and all(after[key] == pin for key,pin in assets.items()),
            "Changed recovered gallery catalogs")
    expect(pair,schema="RVX.GalleryHostPair.v3",prefix=RECOVERED,baseline=BANDED,
           catalogFiles=assets,manifestsEqual=True,programsEqual=True,evidenceComplete=True,
           passed=True,errors=[],visualApproval=False,performanceQualification=False)
    require(set(pair["archives"]) == set(RELEASES) and set(pair["platforms"]) == {"DX12","Vulkan"},
            "Wrong recovered host-pair generations or programs")
    for previous, sha256 in previous_hosts.items():
        expect(pair["archives"][previous],hostSha256=sha256,archiveSha256=prior["archives"][previous],
               inputCount=353)
    expect(pair["archives"][RECOVERED],hostSha256=host,archiveSha256=archive_pin,inputCount=353)
    return dict(previous_hosts,**{RECOVERED:host})


def recovered(ledger):
    import gallery_host_pair

    baseline, prior = banded(ledger)
    original, prior_pin = checked_identity(ledger,BANDED)
    require(canonical(original) == canonical(prior), "Changed banded gallery catalog proof")
    label = gallery_host_pair.pair_label(RECOVERED)
    pair,pair_pin = locked(ledger,label,LAB/(label+".json"),
        PROGRAM+f"gallery_host_pair.py --prefix {RECOVERED} --output build/RVXBatch01/{label}.json")
    require(canonical(pair) == canonical(gallery_host_pair.inspect_d(ledger)), "Changed recovered host-pair proof")
    path = LAB/(RECOVERED+"-inputs/index.json")
    name = RECOVERED+"-input-archive"
    doc,archive_pin = locked(ledger,name,path,
        PROGRAM+f"transport_cost.py --prefix {RECOVERED} --archive --output "+path.relative_to(scene.ROOT).as_posix())
    expect(doc,schema="RVX.SceneTransportCostInputs.v1",prefix=RECOVERED)
    root = transport_cost.replay_root(RECOVERED,name,ledger)
    require(root == path.parent, "Unbound recovered input root")
    before = parse(checked_bytes(LAB/(BANDED+"-inputs/index.json"),prior["archives"][BANDED]))["files"]
    hosts = bind_recovered(before,doc["files"],prior,pair,archive_pin)
    program_label = RECOVERED+"-programs"
    _,program_pin = locked(ledger,program_label,LAB/(program_label+".json"),
        PROGRAM+f"gallery_bands.py --before {BANDED} --after {RECOVERED} --spirv-reference {BANDED} "
        f"--output build/RVXBatch01/{program_label}.json")
    expect(pair["archives"][RECOVERED],programsSha256=program_pin)
    for relative,pin in prior["catalogFiles"].items():
        checked_bytes(root/relative,pin)
        checked_bytes(scene.BUILD/relative,pin)
    result = dict(prior,schema="RVX.GalleryCatalogTransition.v4",prefix=RECOVERED,
                  archives=dict(prior["archives"],**{RECOVERED:archive_pin}),hosts=hosts,
                  priorCatalogProofSha256=prior_pin,hostPairSha256=pair_pin,recoveryProgramsSha256=program_pin)
    return baseline,result


def rebuild(ledger, prefix):
    if prefix == RECOVERED:
        return recovered(ledger)
    if prefix == BANDED:
        return banded(ledger)
    if prefix == REPAIRED:
        return repaired(ledger)
    return inspect(ledger)


def selected(ledger, prefix):
    if not is_gallery(prefix):
        return history.registered_matrix(LAB/"matrix.json",ledger)
    proof,_ = checked_identity(ledger, prefix)
    current, result = rebuild(ledger, prefix)
    require(canonical(proof)==canonical(result),"Gallery catalog proof changed")
    return current, result["baselineSha256"]


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--prefix", required=True, choices=RELEASES)
    cli.add_argument("--output", type=Path, required=True)
    args = cli.parse_args()
    require(args.output.absolute()==LAB/(proof_label(args.prefix)+".json"),"Unexpected catalog proof path")
    try:
        ledger = parse(checked_bytes(scene.ROOT/"feature_list.json"))
        _, report = rebuild(ledger, args.prefix)
    except (ValueError,TypeError,KeyError,IndexError,OverflowError,OSError,RuntimeError) as err:
        report = dict(passed=False,evidenceComplete=False,errors=[f"{type(err).__name__}: {err}"])
    matrix.write_output(args.output,report)
    print(report.get("delta",report["errors"]))
    return 0 if report["passed"] else 1


if __name__=="__main__":
    raise SystemExit(main())
