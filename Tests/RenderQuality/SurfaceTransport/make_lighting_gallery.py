"""Build the offline lighting viewer from registered, full-resolution captures."""
import argparse
from io import BytesIO
import json
from pathlib import Path

from PIL import Image

from make_gallery import APIS, HEADER, ROOT, SIZE, Archive, expect, require, sha


CAPTURES = ROOT / "build/win_x64_release/RealScene/Captures"
SCENES = ("bistro-showcase", "authored-living-room", "roadside-station", "rainfall-gorge")
PROFILES = {"diffuse": ("realtime", 1), "lit": ("cinematic", 2)}
ARMS = ("dark", "red", "blocked")
MODES = ("direct", "diffuse", "lit")
OUTPUT = ROOT / "ArchitectureReview/SceneLighting.html"


def index(rows, *keys):
    result = {tuple(row[k] for k in keys): row for row in rows}
    require(len(result) == len(rows), f"Duplicate entries for {keys}")
    return result


class LightingArchive(Archive):
    def __init__(self, root):
        super().__init__(root)
        self.images = {}
        self.pngs = {}
        self.studies = {}

    def read(self, path, label):
        key = path.relative_to(ROOT).as_posix()
        entry, = [e for e in self.entries if e["verificationId"] == label]
        plan, = [p for p in self.plans if p["id"] == label]
        expect(plan, required=True, expectedArtifact=key)
        expect(entry, command=plan["command"], artifact=key, result="passed", exitCode=0)
        pin = entry["artifactSha256"].lower()
        require(self.pins.setdefault(key, pin) == pin, f"Inconsistent registration for {key}")
        return json.loads(self.checked(path, pin)), pin

    def analysis(self, name, schema, **fields):
        doc, pin = self.read(self.root / (name + ".json"), name)
        expect(doc, schema=schema, **fields)
        return doc, pin

    def pack(self, path, digest, sample_path, sample_digest, run_id, api, tick, scene, points=()):
        require(run_id not in self.images, f"Duplicate capture {run_id}")
        sample = json.loads(self.checked(sample_path, sample_digest))
        expect(sample, backend=api, requestedBackend=api, width=SIZE[0], height=SIZE[1], sampleName=scene,
               validationRunId=run_id, screenshotPath=str(path), **{"pass": True})
        expect(sample["visualContractReceipt"], satisfied=True, captureTick=tick, observedPipeline="deferred")
        raw = self.checked(path, digest)
        require(raw.startswith(HEADER) and len(raw) == len(HEADER) + 3 * SIZE[0] * SIZE[1], f"Invalid P6 {path}")
        rgb = raw[len(HEADER):]
        image = Image.frombytes("RGB", SIZE, rgb)
        for point in points:
            x, y = point["x"], point["y"]
            require(0 <= x < SIZE[0] and 0 <= y < SIZE[1] and list(image.getpixel((x, y))) == point[api],
                    f"Outlier disagrees with source {path}")
        stream = BytesIO()
        image.save(stream, "PNG", compress_level=3)
        png = stream.getvalue()
        with Image.open(BytesIO(png)) as restored:
            require(restored.mode == "RGB" and restored.size == SIZE and restored.tobytes() == rgb,
                    f"PNG round trip failed for {path}")
        filename = run_id + ".png"
        self.pngs[filename] = png
        self.images[run_id] = dict(png=filename, pngSha256=sha(png), ppm=path.relative_to(ROOT).as_posix(),
                                   imageSha256=digest.lower(), report=sample_path.relative_to(ROOT).as_posix(),
                                   reportSha256=sample_digest.lower(), backend=api, tick=tick,
                                   frame=sample["presentedFrameSequence"])
        return run_id

    def capture(self, run, study_pin, image_pin, scene, api, tick, profile, **kwargs):
        folder = CAPTURES / run
        if run not in self.studies:
            self.studies[run] = self.read(folder / "study.json", run)
        doc, pin = self.studies[run]
        require(pin == study_pin.lower(), f"Changed study {run}")
        expect(doc, schema="RVX.RealSceneStudy", runId=run, backend=api, captureTick=tick, showcaseProfile=profile,
               view="hero" if tick == 120 else "walkthrough", width=SIZE[0], height=SIZE[1])
        stem = scene + "-deferred"
        item, = [r for r in doc["results"] if r["scene"] == scene]
        sample = folder / (stem + ".json")
        expect(item, pipeline="deferred", runId=run + "-" + stem, report=str(sample))
        require(item["imageSha256"].lower() == image_pin.lower(), f"Changed study image {run}")
        return self.pack(folder / (stem + ".ppm"), image_pin, sample, item["reportSha256"],
                         item["runId"], api, tick, scene, **kwargs)


def heroes(archive):
    hero, hero_pin = archive.analysis("scene-round-hero", "RVX.SceneTransport.v1", passed=True, short=False,
                                       errors=[], visualApproval=False)
    clip, clip_pin = archive.analysis("clip04-parity", "RVX.ProjectionParity.v1", passed=True, prefix="clip04",
                                       comparisonCompleted=True, evidenceComplete=True)
    delta, _ = archive.analysis("scene-round-outliers", "RVX.SceneOutliers.v1", passed=True, short=False,
                                visualApproval=False, inputSha256=hero_pin, controlSha256=clip_pin,
                                executableSha256=hero["executableSha256"],
                                controlExecutableSha256=clip["currentExecutableSha256"])
    studies = index(hero["studies"] + [row["current"] for row in clip["studies"]], "runId")
    current = index(hero["frames"], "scene", "mode", "backend")
    controls = index(clip["pairs"], "scene", "profile", "backend")
    pairs = index(delta["pairs"], "scene", "mode")
    require(len(current) == len(controls) == 16 and len(pairs) == len(delta["controls"]) == len(studies) == 8,
            "Unexpected hero matrix")
    result = {}
    for scene in SCENES:
        result[scene] = {}
        for mode, (profile, spp) in PROFILES.items():
            pair = pairs[scene, mode]
            expect(pair, profile=profile, tick=120, control=scene + "/" + profile)
            group = result[scene][mode] = {}
            for key, prefix, observation in (("control", "clip04", delta["controls"][pair["control"]]),
                                             ("round", "scene04r", pair)):
                rgb = observation["rgb8"]
                expect(rgb, pixelCount=SIZE[0] * SIZE[1])
                points = [{k: p[k] for k in ("x", "y", "dx12", "vulkan", "maxError")}
                          for p in observation["over16"]["worstPoints"]]
                group[key] = dict(mean=rgb["meanAbsoluteChannelError"], peak=rgb["peakAbsoluteChannelError"],
                                  over16=observation["over16"]["pixels"], over64=observation["over64"]["pixels"],
                                  points=points)
                for api in APIS:
                    run = f"{prefix}-capture-{profile}-{api}"
                    if key == "round":
                        frame = current[scene, mode, api]
                        expect(frame, tick=120, samples=spp, profile=profile)
                        group[key]["ssr"] = frame["screen"]
                    else:
                        frame = controls[scene, profile, api]["current"]
                    stem = scene + "-deferred"
                    expect(frame, scene=scene, backend=api, profile=profile, runId=run + "-" + stem,
                           image=str(CAPTURES / run / (stem + ".ppm")), report=str(CAPTURES / run / (stem + ".json")))
                    identity = observation["identity"][api]
                    expect(identity, runId=frame["runId"], tick=120, backend=api, profile=profile)
                    expect(identity["hashes"], imageSha256=frame["imageSha256"].lower(),
                           reportSha256=frame["reportSha256"].lower())
                    image = archive.capture(run, studies[run,]["studySha256"], frame["imageSha256"], scene,
                                            api, 120, profile, points=points)
                    expect(archive.images[image], reportSha256=frame["reportSha256"].lower())
                    group[key][api] = image
    return result, hero["adapter"]


def lightbox(archive):
    doc, _ = archive.analysis("scene-lightbox-comparison", "RVX.SceneGI.Lightbox.v1", supported=True,
                              evidenceComplete=True, visualApproval=False)
    frames = index(doc["frames"], "arm", "mode", "backend")
    require(len(frames) == 18, "Unexpected lightbox matrix")
    output = {}
    regions = {}
    for arm in ARMS:
        base = "scene-lightbox-" + arm
        fixture, _ = archive.read(archive.root / base / "fixture.json", base + "-source")
        expect(fixture, schema="RVX.SceneGI.Offscreen.v1", variant=arm)
        if not regions:
            regions = fixture["regions"]
        expect(fixture, regions=regions)
        for api in APIS:
            comparison = doc["comparisons"][api]
            expect(comparison, supported=True)
            for mode in MODES:
                row = frames[arm, mode, api]
                expect(row, emitterAndBlockerOffscreen=True)
                run = f"{base}-{mode}-{api}"
                folder = archive.root / run
                receipt, pin = archive.read(folder / "receipt.json", run)
                expect(receipt, api=api, mode=mode, exitCode=0)
                expect(row, receiptSha256=pin, imageSha256=receipt["files"]["frame.ppm"])
                group = output.setdefault(api, {}).setdefault(mode, {})
                for region in ("mirror", "matte"):
                    values = comparison["observations"][region][mode]
                    require(values[arm] == row["regions"][region], "Changed measurement region")
                    group[region] = dict(gain=values["redGain"], suppression=values["suppression"])
                group[arm] = archive.pack(folder / "frame.ppm", row["imageSha256"], folder / "sample.json",
                                          receipt["files"]["sample.json"], run, api, 120, "model-viewer")
    return output, regions


def northline(archive):
    doc, _ = archive.analysis("scene-north-lighting", "RVX.NorthlineLightCheckpoints.v1", passed=True,
                              camera="walkthrough")
    result = {}
    for api in APIS:
        check = doc["observations"][api]
        expect(check, lightKeyChanged=True)
        group = result[api] = {}
        for tick in (360, 480):
            state = check["states"][str(tick)]
            run = f"scene-full-north-tour-{tick}-{api}"
            expect(state, run=run, spotLights=4 if tick == 360 else 9)
            require(state["inspectionCandela"] == (0 if tick == 360 else 814) and len(state["windowMeanY8"]) == 8,
                    "Unexpected inspection lights")
            image = archive.capture(run, state["studySha256"], state["imageSha256"], "roadside-station",
                                    api, tick, "realtime")
            group[tick] = dict(image=image, cd=state["inspectionCandela"], spots=state["spotLights"],
                               mean=state["meanY8"], draws=state["localDraws"])
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    archive = LightingArchive(args.root)
    folder = archive.root / "scene-light-gallery"
    require(args.output.absolute() == OUTPUT and OUTPUT.parent.resolve(strict=True) == OUTPUT.parent,
            "Unexpected viewer path")
    require(not OUTPUT.exists() and not folder.exists(), "Gallery already exists")
    scenes, adapter = heroes(archive)
    box, regions = lightbox(archive)
    north = northline(archive)
    require(len(archive.pngs) == len(archive.images) == 54, "Incomplete gallery")
    manifest = dict(schema="RVX.SceneLightingGallery.v1", width=SIZE[0], height=SIZE[1], reports=archive.pins,
                    captures=archive.images)
    raw = (json.dumps(manifest, ensure_ascii=False, allow_nan=False, indent=2) + "\n").encode()
    data = dict(scenes=scenes, adapter=adapter, box=box, regions=regions, north=north,
                manifestSha256=sha(raw), images=archive.images)
    payload = json.dumps(data, ensure_ascii=False, allow_nan=False, separators=(",", ":")).replace("<", r"\u003c")
    page = HTML.replace("__LIGHTING__", payload)
    # Complete all source and losslessness checks before creating any output.
    folder.mkdir()
    for name, content in [*archive.pngs.items(), ("manifest.json", raw)]:
        with (folder / name).open("xb") as stream:
            stream.write(content)
    with OUTPUT.open("x", encoding="utf-8", newline="\n") as stream:
        stream.write(page)
    print(f"Verified {len(archive.pins)} registered artifacts, 54 lossless PNGs. {OUTPUT}")


HTML = r"""<!doctype html>
<html lang="zh-CN">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src file:; style-src 'unsafe-inline'; script-src 'unsafe-inline'; base-uri 'none'">
<title>场景光照对照 · RenderVerseX</title>
<style>
:root{color-scheme:dark;--ink:#efeee7;--dim:#a9b4b6;--line:#344043;--accent:#8de3ca;--gold:#f4cb88;
  --mono:"Cascadia Mono",Consolas,monospace;font:15px/1.6 "Microsoft YaHei UI","PingFang SC",sans-serif;
  background:#101517;color:var(--ink)}
*{box-sizing:border-box}
body{margin:auto;max-width:1740px;padding:24px clamp(16px,3.8vw,74px) 52px}
header,nav,.row,.strip,.labels,footer{display:flex;align-items:center;flex-wrap:wrap;gap:10px}
header,footer,.labels,.strip{justify-content:space-between}
header{border-bottom:1px solid var(--line);padding-bottom:14px}
header strong{font:700 16px var(--mono);letter-spacing:.08em}
header strong:before{content:"";display:inline-block;vertical-align:-2px;width:18px;height:15px;
  background:repeating-linear-gradient(110deg,var(--accent) 0 3px,transparent 3px 6px);margin-right:11px}
small,footer,.tag,#scale{font:12px/1.6 var(--mono);letter-spacing:.05em;color:var(--dim)}
h1{font:600 clamp(28px,3.2vw,48px)/1.35 "STZhongsong","Songti SC","SimSun",serif;letter-spacing:.045em;margin:20px 0}
h2{font-size:18px;font-weight:600;margin:0 0 6px}
p{margin:10px 0;color:var(--dim);font-size:14px}
nav{gap:0;border-bottom:1px solid var(--line);margin-bottom:22px}
button,select{background:#172023;border:1px solid #415155;border-radius:4px;padding:7px 12px;
  color:inherit;font:inherit;font-size:14px;cursor:pointer;min-height:38px;max-width:100%}
button:hover,select:hover{border-color:var(--accent);color:var(--accent)}
button[aria-pressed=true]{background:var(--accent);border-color:var(--accent);color:#092822}
nav button{background:none;color:var(--dim);font-size:16px;border:0;border-bottom:2px solid transparent;
  border-radius:0;min-height:48px;padding:9px 18px;transition:background .16s,color .16s}
nav button[aria-pressed=true]{background:#182b2a;color:var(--accent);border-color:var(--accent)}
nav button:nth-child(5){margin-left:auto}
nav button:nth-child(n+5):before{content:"◇ ";color:var(--gold)}
button:focus-visible,select:focus-visible,a:focus-visible,input:focus-visible{outline:2px solid var(--gold);outline-offset:2px}
main{display:grid;grid-template-columns:minmax(0,1fr) 300px;gap:clamp(18px,2.3vw,42px)}
article,aside{min-width:0}
.strip{gap:12px}
.row{gap:6px}
.labels{margin:15px 0 8px;display:grid;grid-template-columns:1fr 1fr;gap:4px;font-size:14px}
.labels a:last-child{text-align:right;color:var(--gold)}
a{color:var(--accent);text-decoration:none}
a:hover{text-decoration:underline}
#viewport{position:relative;aspect-ratio:16/9;overflow:hidden;isolation:isolate;cursor:ew-resize;
  user-select:none;touch-action:pan-y;background:#080b0c;outline:1px solid var(--line)}
#viewport.zoomed{touch-action:none;cursor:grab}
#viewport.zoomed:active{cursor:grabbing}
#viewport img,#mask{position:absolute;inset:0;width:100%;height:100%;pointer-events:none;transform-origin:0 0}
#viewport.zoomed img{image-rendering:pixelated}
#mask{clip-path:inset(0 50% 0 0)}
#edge{position:absolute;top:0;bottom:0;left:50%;width:2px;background:#fff;
  transform:translateX(-50%);box-shadow:0 0 3px #000}
#edge:after{content:"‹ ›";position:absolute;top:50%;left:50%;transform:translate(-50%,-50%);
  font:bold 20px/32px var(--mono);width:36px;border:1px solid white;border-radius:4px;text-align:center;background:#132125dc}
#edge{cursor:ew-resize;touch-action:none}
#error{position:absolute;inset:0;background:#172023;color:var(--gold);padding:20px}
#range{accent-color:var(--accent);flex:1;min-width:50px;cursor:ew-resize}
.tools{margin-top:14px}
.tools button{padding:4px 11px}
aside{border-top:2px solid var(--accent);padding-top:12px}
.tag{color:var(--accent);margin-bottom:9px}
#metrics{margin:16px 0;border-top:1px solid var(--line)}
#metrics div{display:flex;justify-content:space-between;gap:8px;padding:9px 0;border-bottom:1px solid var(--line);font-size:14px}
#metrics b{font:16px/1.4 var(--mono);text-align:right}
#locate{display:grid;grid-template-columns:1fr 1fr;gap:6px}
#locate button{font:13px/1.5 var(--mono);padding:6px}
#readout{color:var(--gold);font:13px/1.7 var(--mono);white-space:pre-line}
details{border-top:1px solid var(--line);margin-top:24px;padding:14px 0;overflow-wrap:anywhere;color:var(--dim)}
summary{cursor:pointer;color:var(--ink)}
pre{white-space:pre-wrap;font:13px/1.7 var(--mono);overflow-wrap:anywhere}
footer{border-top:1px solid var(--line);padding-top:14px}
[hidden]{display:none!important}
@media(max-width:1040px){main{grid-template-columns:minmax(0,1fr)}aside{margin-top:4px}nav button{padding:8px 12px}}
@media(max-width:760px){
  body{padding-top:16px}header{gap:4px}header strong{font-size:14px}small{font-size:11px}
  h1{margin:14px 0}nav{display:grid;grid-template-columns:repeat(3,1fr);margin-bottom:16px}
  nav button{font-size:14px;padding:7px 1px;min-height:43px}nav button:nth-child(5){margin-left:0}
  .strip{gap:8px}.strip>select,.strip>.row{width:100%}.strip>.row button{flex:1}
  button,select{font-size:13px;padding:6px 8px}.labels{font-size:12px;margin-top:12px}
  .tools{margin-top:9px}.tools button{padding:4px 8px}#range{width:70px}
  footer{display:grid;gap:4px}p{font-size:13px}
}
</style>
<header><strong>RenderVerseX</strong><small>04 &nbsp; / &nbsp; LIGHT TRANSPORT</small></header>
<div class="strip"><h1>场景光照对照</h1><small id="device"></small></div>
<nav aria-label="切换场景">
  <button data-scene="bistro-showcase">Bistro</button><button data-scene="authored-living-room">灰白客厅</button>
  <button data-scene="roadside-station">北线车站</button><button data-scene="rainfall-gorge">雨落峡谷</button>
  <button data-scene="box">屏外灯箱</button><button data-scene="north">检修灯</button>
</nav>
<main>
<article>
  <div class="strip">
    <div class="row" id="modes" role="group" aria-label="光照模式">
      <button data-mode="direct">直接光</button><button data-mode="diffuse">漫反射 GI</button>
      <button data-mode="lit">GI ＋ 反射</button>
    </div>
    <select id="axis" aria-label="四景对照方式">
      <option value="dx12">DX12 · 历史与本轮</option><option value="vulkan">Vulkan · 历史与本轮</option>
      <option value="round">本轮 · DX12 与 Vulkan</option><option value="control">历史 · DX12 与 Vulkan</option>
    </select>
    <select id="arms" aria-label="灯箱对照方式">
      <option value="dark">熄灯与红光</option><option value="blocked">红光与遮挡</option>
    </select>
    <div class="row" id="apis" role="group" aria-label="图形后端">
      <button data-api="dx12">DX12</button><button data-api="vulkan">Vulkan</button>
    </div>
  </div>
  <div class="labels"><a target="_blank" rel="noopener" id="a"></a><a target="_blank" rel="noopener" id="b"></a></div>
  <div id="viewport">
    <img id="right" alt=""><div id="mask"><img id="left" alt=""></div><div id="edge"></div>
    <div id="error" role="alert" hidden>原图加载失败，请检查本地 PNG 文件和清单。</div>
  </div>
  <div class="row tools">
    <button id="middle">居中</button><input id="range" type="range" aria-label="左图占比" min="0" max="100" value="50">
    <button data-scale="0">全图</button><button data-scale="1">原大</button><button data-scale="4">4×</button>
  </div>
  <p id="hint"></p>
  <p id="profile"></p>
</article>
<aside aria-live="polite">
  <div class="tag" id="tag"></div><h2 id="heading"></h2>
  <div id="metrics"></div><p id="meaning"></p><div id="locate"></div>
  <p id="readout"></p><p id="scope"></p>
</aside>
</main>
<details><summary>采集记录与文件校验</summary>
  <pre id="proof"></pre>
  <a id="manifest" href="../build/RVXBatch01/scene-light-gallery/manifest.json" target="_blank" rel="noopener">打开 54 张原图的 SHA-256 清单 ↗</a>
</details>
<footer><span>2560 × 1440 &nbsp; / &nbsp; RGB8 &nbsp; / &nbsp; PPM → PNG</span>
<span>仅供画面对照，未做视觉验收或性能评定。</span></footer>
<script type="application/json" id="data">__LIGHTING__</script>
<script>
'use strict';
const $ = id => document.getElementById(id);
const data = JSON.parse($('data').textContent);
const assets = new URL('.', $('manifest').href);
const apiNames = {dx12:'DX12', vulkan:'Vulkan'};
const modeNames = {direct:'direct', diffuse:'diffuse', lit:'lit'};
let scene='bistro-showcase', mode='lit', api='dx12', scale=0, drag=null;
let cx=1280, cy=720;
const viewport=$('viewport'), range=$('range');
$('device').textContent=data.adapter+'  /  2560 × 1440';
function select(key, value) {
  for(const button of document.querySelectorAll('[data-'+key+']'))
    button.setAttribute('aria-pressed', String(button.dataset[key]===String(value)));
}
function split(value) {
  range.value=value;
  $('mask').style.clipPath='inset(0 '+(100-range.value)+'% 0 0)';
  $('edge').style.left=range.value+'%';
  $('edge').hidden=range.value==='0'||range.value==='100';
}
function zoom(level, x=cx, y=cy) {
  scale=level;
  const {width:w,height:h}=viewport.getBoundingClientRect();
  const factor=Math.max(level, w/2560);
  const clamp=(v,extent,radius)=>Math.min(extent-radius,Math.max(radius,v));
  cx=level ? clamp(x,2560,w/(2*factor)) : 1280;
  cy=level ? clamp(y,1440,h/(2*factor)) : 720;
  for(const img of [$('left'),$('right')]){
    img.style.width=level ? (2560*factor)+'px' : '100%';
    img.style.height=level ? (1440*factor)+'px' : '100%';
    img.style.transform=level ? 'translate('+(w/2-cx*factor)+'px,'+(h/2-cy*factor)+'px)' : '';
  }
  viewport.classList.toggle('zoomed',!!level);
  select('scale',level);
  $('hint').textContent=level ? '拖动画面平移，拖动白线或下方滑杆对照。点击图名可打开原图。'
    : '拖动画面分隔线，或选中滑杆后按方向键。点击图名可打开原图。';
}
function show(ids, labels) {
  $('error').hidden=true;
  const proof=ids.map((id,i)=>{
    const row=data.images[id], img=$(i?'right':'left'), link=$(i?'b':'a');
    link.href=new URL(row.png,assets).href;
    link.textContent=(i?'B  ':'A  ')+labels[i]+' ↗';
    img.alt=labels[i];
    img.onerror=()=>{$('error').hidden=false};
    img.src=link.href;
    return link.textContent+'  /  Frame '+row.frame+'\n'+row.ppm+'\nPPM  '+row.imageSha256+'\nPNG  '+row.pngSha256;
  });
  $('proof').textContent=proof.join('\n\n')+'\n\nmanifest.json  '+data.manifestSha256;
}
function stats(tag, title, rows, meaning, scope) {
  $('tag').textContent=tag;
  $('heading').textContent=title;
  $('metrics').replaceChildren();
  for(const [label,value] of rows){
    const row=document.createElement('div'), number=document.createElement('b');
    number.textContent=value;
    row.append(label,number);
    $('metrics').append(row);
  }
  $('meaning').textContent=meaning;
  $('scope').textContent=scope;
}
function locator(label,x,y,level,note,axis) {
  const button=document.createElement('button');
  button.textContent=label;
  button.onclick=()=>{
    if(axis && $('axis').value!==axis){ $('axis').value=axis; render(); }
    zoom(level,x+.5,y+.5);
    split(50);
    $('readout').textContent=note;
    viewport.scrollIntoView({block:'nearest'});
  };
  $('locate').append(button);
}
function hero() {
  const group=data.scenes[scene][mode], axis=$('axis').value;
  const backend=apiNames[axis], key=backend?'round':axis, values=group[key];
  const series=key==='round'?'本轮':'历史';
  if(backend) show([group.control[axis],group.round[axis]],['历史 · '+backend,'本轮 · '+backend]);
  else show([values.dx12,values.vulkan],[series+' · DX12',series+' · Vulkan']);
  $('profile').textContent='Hero · Tick 120 · '+(mode==='lit'?'Cinematic · 本轮 lit，2 spp，含受光反射。':
    'Realtime · 本轮 diffuse，1 spp。')+'本轮屏幕空间反射'+(group.round.ssr?'开启。':'关闭。')+
    '历史图来自 clip04/current 同档位采集。两档的采样数和渲染配置同时变化。';
  stats('HERO   /   DX12 × VULKAN',series+'跨后端差异',
    [['平均通道绝对差',values.mean.toFixed(4)],['最大通道绝对差',values.peak],
     ['差值 > 16 的像素',values.over16.toLocaleString('zh-CN')],['差值 > 64 的像素',values.over64.toLocaleString('zh-CN')]],
    '按每个像素的最大 RGB8 通道绝对差计数。点选左上角起算的坐标，切到'+series+'双后端原图并放大 4 倍。',
    '统计只覆盖同一时刻的 DX12 与 Vulkan 画面。历史版本与本轮的时间累积可能不同，单帧无法判定闪烁或差异成因。');
  for(const point of values.points.slice(0,4)){
    const {x,y,dx12,vulkan,maxError}=point;
    locator('('+x+', '+y+')',x,y,4,'('+x+', '+y+')   Δ '+maxError+'\nDX12   '+dx12.join(' ')+'\nVulkan '+vulkan.join(' '),key);
  }
}
function lightbox() {
  const group=data.box[api][mode], {mirror,matte}=group;
  const dark=$('arms').value==='dark';
  show(dark?[group.dark,group.red]:[group.red,group.blocked],dark?['熄灯','红光']:['红光','遮挡']);
  $('profile').textContent='Hero · Tick 120 · '+apiNames[api]+' · '+modeNames[mode]+
    (mode==='direct'?' · 关闭 SceneGI。':' · 1 spp。')+'发光板与遮挡物均在主相机视锥外，屏幕空间反射关闭。';
  stats('LIGHTBOX   /   '+apiNames[api], '屏外红光传递',
    [['镜面红色增量',mirror.gain.toFixed(3)],['镜面遮挡抑制率',mirror.suppression===null?'无正增量':(mirror.suppression*100).toFixed(2)+'%'],
     ['哑光红色增量',matte.gain.toFixed(3)]],
    '在 128 × 128 像素区域计算 R − (G + B) / 2，记录点亮相对熄灯的增量。抑制率由遮挡后的残余绝对值计算。',
    '结果限于这组镜面、哑光区域与屏外光源布局。显示像素无法直接衡量场景辐射误差。');
  for(const [key,name] of [['mirror','镜面'],['matte','哑光']]){
    const [x,y,w,h]=data.regions[key];
    locator(name+'区域',x+w/2,y+h/2,1,name+'区域  ('+x+', '+y+')  '+w+' × '+h);
  }
}
function northline() {
  const {360:off,480:on}=data.north[api];
  show([off.image,on.image],['检修灯关 · 360','检修灯开 · 480']);
  $('profile').textContent='Northline · 漫游 · '+apiNames[api]+' · Realtime · diffuse · 1 spp。两次采集到达同一开关位置。';
  stats('NORTHLINE   /   '+apiNames[api],'检修灯关与开',
    [['检修灯光强',off.cd+' → '+on.cd+' cd'],['聚光灯数量',off.spots+' → '+on.spots],
     ['局部阴影绘制',off.draws+' → '+on.draws],['八帧平均 Y8',off.mean.toFixed(2)+' → '+on.mean.toFixed(2)]],
    '左图取自 Tick 360，右图取自 Tick 480。Y8 使用各自截至该时刻的连续八帧显示亮度。',
    '两个窗口独立采集，未覆盖切换瞬间，视角也可能不同。整体亮度变化包含多项光照贡献。');
}
function render() {
  const box=scene==='box', north=scene==='north';
  $('modes').hidden=north;
  document.querySelector('[data-mode=direct]').hidden=!box;
  $('arms').hidden=!box;
  $('axis').hidden=box||north;
  $('apis').hidden=!box&&!north;
  $('locate').replaceChildren();
  $('readout').textContent='';
  select('scene',scene); select('mode',mode); select('api',api);
  split(50); zoom(0);
  if(box) lightbox(); else if(north) northline(); else hero();
}
document.querySelectorAll('button[data-scene],button[data-mode],button[data-api],button[data-scale]').forEach(button=>{
  button.onclick=()=>{
    const d=button.dataset;
    if(d.scale!==undefined){zoom(Number(d.scale));return}
    if(d.scene){
      scene=d.scene;
      if(scene!=='box'&&mode==='direct')mode='lit';
    }
    if(d.mode)mode=d.mode;
    if(d.api)api=d.api;
    render();
  };
});
$('axis').onchange=$('arms').onchange=render;
range.oninput=()=>split(range.value);
$('middle').onclick=()=>split(50);
function move(e){
  if(!drag||e.pointerId!==drag.id)return;
  const rect=viewport.getBoundingClientRect();
  if(drag.pan)zoom(scale,drag.cx+(drag.x-e.clientX)/scale,drag.cy+(drag.y-e.clientY)/scale);
  else split(100*(e.clientX-rect.left)/rect.width);
}
viewport.onpointerdown=e=>{
  if(!e.isPrimary||e.button!==0)return;
  viewport.setPointerCapture(e.pointerId);
  drag={id:e.pointerId,x:e.clientX,y:e.clientY,cx,cy,pan:scale&&e.target!==$('edge')};
  move(e);
};
viewport.onpointermove=move;
viewport.onlostpointercapture=()=>{drag=null};
window.onresize=()=>zoom(scale);
render();
</script>
</html>"""


if __name__ == "__main__":
    main()
