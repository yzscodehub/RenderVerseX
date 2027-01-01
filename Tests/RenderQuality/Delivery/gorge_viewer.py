"""Export a local, lossless viewer of the registered Gorge sampling windows."""
import argparse
from io import BytesIO
import json
from pathlib import Path
import re
import shlex

import numpy as np
from PIL import Image

import gorge_sampling as audit
from matrix import checked_bytes, digest, expect, parse, require
from scene_transport import APIS, ROOT


HOME = ROOT/"build/RVXBatch01"
OUTPUT = ROOT/"ArchitectureReview/SceneSampling.html"
SIZE = (2560,1440)
DISPLAY = ("full","alpha","shared","both")
PAIRS = (("full","shared"),("alpha","both"),("full","alpha"),("shared","both"))


def relative(path):
    return path.relative_to(ROOT).as_posix()


def read_report(prefix, api, feature, pins):
    path = HOME/f"{prefix}-optical-{api}.json"
    key = relative(path)
    entry, = (e for e in feature["evidence"] if e.get("artifact") == key)
    plan, = (p for p in feature["verification"] if p["id"] == entry["verificationId"])
    expect(plan,expectedArtifact=key)
    expect(entry,command=plan["command"])
    pin = pins[key] = entry["artifactSha256"].lower()
    report = parse(checked_bytes(path,pin))
    expect(report,schema="RVX.GorgeSampling.v1",prefix=prefix,backend=api,evidenceComplete=True,
           errors=[],visualApproval=False,performanceQualification=False,limits=audit.LIMITS)
    # A completed optical failure is useful evidence. Missing inputs are not.
    require(type(report["passed"]) is bool, "Missing optical verdict")
    expect(entry,result="passed" if report["passed"] else "failed",exitCode=0 if report["passed"] else 1)
    command = shlex.split(plan["command"])
    script = "Tests/RenderQuality/Delivery/gorge_sampling.py"
    require(command.count(script) == 1, "Wrong optical verifier")
    options = command[command.index(script)+1:]
    require(len(options)%2 == 0, "Incomplete optical command")
    fixed, overrides = {}, []
    for option,value in zip(options[::2],options[1::2],strict=True):
        if option == "--run":
            overrides.append(value)
        else:
            require(option not in fixed, "Duplicate optical option")
            fixed[option] = value
    require(fixed == {"--prefix":prefix,"--backend":api,"--output":key}, "Wrong optical command")
    expect(report,selection=audit.selected_runs(prefix,api,overrides))
    require(set(report["observations"]) == set(audit.ARMS), "Incomplete sampling matrix")
    return report


def pack(rgb):
    require(rgb.dtype == np.uint8 and rgb.shape == (1440,2560,3), "Expected native RGB8")
    raw = rgb.tobytes()
    stream = BytesIO()
    Image.frombytes("RGB",SIZE,raw).save(stream,"PNG",compress_level=3)
    png = stream.getvalue()
    with Image.open(BytesIO(png)) as decoded:
        require(decoded.mode == "RGB" and decoded.size == SIZE and decoded.tobytes() == raw,
                "Lossless RGB8 export failed")
    return png


def archive_arm(api, arm, report, ledger, pins, captures, pngs):
    run = report["selection"][arm]
    state = report["observations"][arm]
    root,study,pin = audit.study_for(run,api,arm,ledger)
    pins[relative(root/"study.json")] = pin
    current, rows = audit.temporal.read_gorge_sampling(root,arm)
    require(current == study, "Study changed while reading "+run)
    audit.validate_frames(rows,arm)
    item, = study["results"]
    expect(state,run=run,studySha256=pin,frames=rows,sourceCommit=study["sourceCommit"],
           **{k:item[k] for k in audit.event.PINS})
    require(study["executableSha256"].lower() == report["product"]["executableSha256"] and
            study["shaderFixtureSha256"].lower() == state["shaderFixtureSha256"],"Mismatched sampling host")
    sample = parse(checked_bytes(root/(audit.STEM+".json"),item["reportSha256"]))
    execution = sample["visualContractReceipt"]["renderExecutionReceipt"]
    # JSON keys are strings. Restore the numeric feature IDs for the verifier.
    passes = audit.raster_passes(execution,arm)
    expect(state,passes={str(k):v for k,v in passes.items()},profileHash=execution["profileHash"],
           finalFrameIdentity=execution["frameIdentity"],finalViewIdentity=execution["viewIdentity"])
    state["passes"] = passes
    state["frames"] = rows
    for row in rows:
        tick = row["tick"]
        name = f"{api}-{arm}-{tick}"
        path = root/row["image"]
        info = captures[name] = dict(run=run,tick=tick,api=api,arm=arm,frame=row["frameSequence"],
                                     ppm=relative(path),imageSha256=row["imageSha256"].lower(),
                                     windowSha256=item["windowSha256"].lower(),studySha256=pin,
                                     reportSha256=item["reportSha256"].lower())
        if arm in DISPLAY:
            png = pack(audit.read_rgb(state,row))
            filename = name+".png"
            pngs[filename] = png
            info.update(png=filename,pngSha256=digest(png))


def display_pair(pair, runs):
    left,right = (runs[pair[k]] for k in ("reference","trial"))
    frames = []
    previous = None
    for a,b,result in zip(left["frames"],right["frames"],pair["frames"],strict=True):
        before,after = audit.read_rgb(left,a),audit.read_rgb(right,b)
        error,delta = audit.errors(before,after)
        peak = None
        if error["maxChannel"]:
            y,x = map(int,np.unravel_index(np.abs(delta).max(axis=2).argmax(),delta.shape[:2]))
            peak = dict(x=x,y=y,a=before[y,x].tolist(),b=after[y,x].tolist())
        frames.append(dict(tick=a["tick"],passed=result["passed"],checks=result["checks"],
                           failedCounters=result.get("counterDifferences",[]),workDifferences=result["workDifferences"],
                           error=error,peak=peak,rayFraction=result["rayFraction"],
                           temporal=audit.residual(previous,delta) if previous is not None else None))
        previous = delta
    return dict(passed=pair["passed"],inputDifferences=pair["inputDifferences"],frames=frames)


def collect(prefix, api, feature, ledger, pins, captures, pngs):
    doc = read_report(prefix,api,feature,pins)
    runs = doc["observations"]
    for arm in audit.ARMS:
        archive_arm(api,arm,doc,ledger,pins,captures,pngs)
    # Recompute all seven comparisons, including both comparison-mode controls.
    # Only archived reports, windows and pixels are needed, not a deployed build.
    pairs = {(a,b):audit.compare(a,b,runs) for a,b in audit.EXACT+audit.DENSITY}
    passed = all(pair["passed"] for pair in pairs.values())
    expect(doc,comparisons=list(pairs.values()),qualityPassed=passed,passed=passed)
    summary = {}
    for arm,state in runs.items():
        summary[arm] = [dict(tick=row["tick"],rays=row["diffuseGI"]["rays"],hits=row["diffuseGI"]["hits"],
                             shadows=row["sceneGI"]["shadowRays"],**row["sceneGI"]["sampling"])
                        for row in state["frames"]]
    controls = {}
    for a,b in (("full","compare"),("shared","compare-shared"),("compare","compare-shared")):
        controls[b if a != "compare" else "density"] = [dict(passed=f["passed"],
            changed=f.get("differentPixels",f.get("error",{}).get("differentPixels")),
            counters=f.get("counterDifferences",[])) for f in pairs[a,b]["frames"]]
    return dict(passed=passed,adapter=doc["product"]["adapter"],runs=summary,controls=controls,
                pairs={a+"-"+b:display_pair(pairs[a,b],runs) for a,b in PAIRS})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prefix",required=True)
    parser.add_argument("--output",type=Path,required=True)
    args = parser.parse_args()
    prefix = args.prefix
    require(re.fullmatch("[a-zA-Z0-9][a-zA-Z0-9-]*",prefix), "Invalid study prefix")
    folder = HOME/(prefix+"-viewer")
    require(HOME.resolve(strict=True) == HOME and args.output.absolute() == OUTPUT and
            OUTPUT.parent.resolve(strict=True) == OUTPUT.parent, "Unexpected viewer path")
    require(not folder.exists() and not OUTPUT.exists(), "Viewer already exists")
    ledger = parse(checked_bytes(ROOT/"feature_list.json"))
    feature, = (f for f in ledger["features"] if f["id"] == "gfx-24")
    pins, captures, pngs = {}, {}, {}
    observations = {api:collect(prefix,api,feature,ledger,pins,captures,pngs) for api in APIS}
    require(len(pngs) == 24 and len(captures) == 36 and len(pins) == 14,"Incomplete export")
    manifest = dict(schema="RVX.GorgeViewer.v1",width=SIZE[0],height=SIZE[1],prefix=prefix,
                    reports=pins,captures=captures)
    raw = (json.dumps(manifest,allow_nan=False,indent=2)+"\n").encode()
    data = dict(apis=observations,manifestSha256=digest(raw),captures=captures,limits=audit.LIMITS)
    payload = json.dumps(data,allow_nan=False,separators=(",",":")).replace("<",r"\u003c")
    html = HTML.replace("__MANIFEST__","../"+relative(folder/"manifest.json")).replace("__DATA__",payload)
    folder.mkdir()
    for filename,blob in [*pngs.items(),("manifest.json",raw)]:
        with (folder/filename).open("xb") as out:
            out.write(blob)
    with OUTPUT.open("x",encoding="utf8",newline="\n") as out:
        out.write(html)
    print(f"Verified {len(captures)} source frames, exported {len(pngs)} lossless PNGs. {OUTPUT}")


HTML = r"""<!doctype html>
<html lang="zh-CN">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src file:; style-src 'unsafe-inline'; script-src 'unsafe-inline'; base-uri 'none'">
<title>雨落峡谷 · 采样复核 · RenderVerseX</title>
<style>
:root{color-scheme:dark;--mono:"Cascadia Mono","Consolas",monospace;--dim:#a9b8b9;--line:#364345;
 --green:#93e6cb;--amber:#f5ca86;--fail:#ffab98;background:#101517;color:#efeee7;
 font:15px/1.6 "Microsoft YaHei UI","PingFang SC",sans-serif}
*{box-sizing:border-box}
body{max-width:1780px;margin:auto;padding:22px clamp(16px,3.6vw,70px) 52px}
header,footer,.row,.rail,.title,.labels,.lensHead,.controls{display:flex;align-items:center;flex-wrap:wrap;gap:8px}
header,footer,.title,.rail,.lensHead,.labels{justify-content:space-between}
header,footer,small,.tag,output{color:var(--dim);font:12px/1.6 var(--mono);letter-spacing:.055em}
header{padding-bottom:15px;border-bottom:1px solid var(--line)}
header strong{font:700 16px var(--mono);letter-spacing:.08em;color:#efeee7}
header strong:before{content:"";display:inline-block;vertical-align:-2px;width:18px;height:15px;
 background:repeating-linear-gradient(110deg,var(--green) 0 3px,transparent 3px 6px);margin-right:11px}
h1{margin:0;font:600 clamp(28px,3vw,48px)/1.3 "STZhongsong","Songti SC","SimSun",serif;letter-spacing:.04em}
.title{padding:21px 0}
h2{margin:0;font-size:17px;font-weight:600}
p{margin:9px 0;color:var(--dim);font-size:14px}
a{color:var(--green);text-decoration:none}
a:hover{text-decoration:underline}
button,select{background:#192225;border:1px solid #455356;border-radius:4px;font:inherit;font-size:14px;
 min-height:38px;padding:6px 12px;cursor:pointer;color:inherit}
button[aria-pressed=true]{background:var(--green);border-color:var(--green);color:#092822}
button:hover{border-color:var(--green)}
:focus-visible{outline:2px solid var(--amber);outline-offset:2px}
.rail{padding:11px 0;border-block:1px solid var(--line);margin-bottom:18px}
.rail button{font-size:15px}
.rail .row{gap:4px}
main{display:grid;grid-template-columns:minmax(0,1fr) minmax(314px,24%);gap:clamp(18px,2.3vw,42px)}
article,aside,figure{margin:0;min-width:0}
.labels{margin-bottom:9px;font-size:14px;display:grid;grid-template-columns:1fr 1fr}
.labels :last-child{text-align:right;color:var(--amber)}
#stage{position:relative;aspect-ratio:16/9;overflow:hidden;touch-action:pan-y;isolation:isolate;cursor:ew-resize;
 user-select:none;background:#080c0d;outline:1px solid var(--line)}
#stage.zoom{cursor:grab;touch-action:none}
#stage.zoom:active{cursor:grabbing}
#stage img,#mask,#fault{position:absolute;inset:0;width:100%;height:100%;pointer-events:none}
#mask{clip-path:inset(0 50% 0 0)}
#stage.zoom img,.lens img{image-rendering:pixelated}
#edge{position:absolute;inset:0 auto 0 50%;width:2px;background:white;transform:translateX(-50%);box-shadow:0 0 3px #000;cursor:ew-resize}
#edge:after{content:"‹ ›";position:absolute;left:50%;top:50%;transform:translate(-50%,-50%);width:36px;
 border:1px solid white;background:#132125df;border-radius:5px;font:bold 20px/32px var(--mono);text-align:center}
#fault{background:#172023;color:var(--fail);padding:20px}
.controls{margin:12px 0}
.controls button{padding:5px 10px}
input{accent-color:var(--green);cursor:ew-resize;min-width:50px;flex:1}
.lensHead{margin-top:16px}
.lenses{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin:9px 0 12px}
.lens{height:134px;overflow:hidden;position:relative;background:#080b0c;border-top:2px solid var(--green)}
.lens:last-child{border-color:var(--amber)}
.lens img{position:absolute;left:50%;top:50%;width:10240px;height:5760px;pointer-events:none}
.lens:after{content:"";position:absolute;width:20px;height:20px;top:50%;left:50%;
 transform:translate(-50%,-50%);outline:1px solid #fafafaca;box-shadow:0 0 2px #000}
.tag,.ok{color:var(--green)}
.bad{color:var(--fail)}
#rayChange{font:500 clamp(30px,3vw,48px)/1.3 var(--mono);letter-spacing:-.04em}
#verdict{margin:5px 0}
.status{font-size:14px;font-weight:600}
aside{border-top:2px solid var(--green);padding-top:11px}
table{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums}
th,td{text-align:right;padding:7px 0;border-bottom:1px solid var(--line);font-size:14px}
th:first-child,td:first-child{text-align:left}
th{color:var(--dim);font-weight:400}
td{font:14px/1.5 var(--mono)}
thead th{font-size:13px}
thead th:nth-child(2){color:var(--green)}
thead th:nth-child(3){color:var(--amber)}
aside h2{margin-top:14px}
aside p{font-size:13px}
#peak{width:100%;margin-top:4px}
#peak:disabled{color:var(--dim);cursor:auto;border-color:var(--line)}
#coordinates{font:13px var(--mono)}
#details{margin-top:14px}
details{border-top:1px solid var(--line);padding:13px 0;margin-top:19px;overflow-wrap:anywhere}
summary{cursor:pointer}
pre{font:13px/1.7 var(--mono);white-space:pre-wrap;overflow-wrap:anywhere;color:var(--dim)}
footer{padding-top:13px;border-top:1px solid var(--line)}
@media(max-width:1060px){main{grid-template-columns:minmax(0,1fr)}.lens{height:158px}.rail>div:first-child{width:100%}}
@media(max-width:740px){
 body{padding-top:14px}header strong{font-size:14px}header,small{font-size:11px}
 .title{padding:14px 0;gap:12px}.title .row{width:100%}.title .status{margin-left:auto}
 .rail{gap:10px;margin-bottom:14px}.rail>div:first-child{display:grid;grid-template-columns:1fr 1fr}
 .rail button{font-size:13px;padding:6px 8px}.labels{font-size:12px}
 .controls{gap:5px}.controls button{font-size:13px;padding:4px 7px}
 .lens{height:110px}p{font-size:13px}th,td{font-size:13px}footer{display:grid}
}
</style>
<header><strong>RenderVerseX</strong><span>05.1 &nbsp; / &nbsp; RAINFALL GORGE</span></header>
<div class="title">
  <h1>雨落峡谷 · 采样复核</h1>
  <div class="row" role="group" aria-label="图形后端">
    <button data-api="dx12">DX12</button><button data-api="vulkan">Vulkan</button><span id="overall" class="status"></span>
  </div>
</div>
<div class="rail">
  <div class="row" role="group" aria-label="对照方式">
    <button data-pair="full-shared">共享 · 完整遮罩</button><button data-pair="alpha-both">共享 · 精简遮罩</button>
    <button data-pair="full-alpha">精简 · 全密度</button><button data-pair="shared-both">精简 · 共享</button>
  </div>
  <div class="row" role="group" aria-label="模拟帧">
    <small>TICK</small><button data-tick="898">898</button><button data-tick="899">899</button><button data-tick="900">900</button>
  </div>
  <span class="status" id="verdict" aria-live="polite"></span>
</div>
<main>
<article>
  <div class="labels"><a id="a" target="_blank" rel="noopener"></a><a id="b" target="_blank" rel="noopener"></a></div>
  <div id="stage">
    <img id="right" alt=""><div id="mask"><img id="left" alt=""></div><div id="edge"></div>
    <div id="fault" role="alert" hidden>图像读取失败，请检查本机 PNG 文件。</div>
  </div>
  <div class="controls">
    <button id="center">居中</button><input id="range" type="range" aria-label="左图占比" min="0" max="100" value="50">
    <button data-zoom="0">全图</button><button data-zoom="1">原大</button><button data-zoom="4">4×</button>
  </div>
  <p id="hint"></p>
  <div class="lensHead"><h2>同位置放大 · 4×</h2><output id="coordinates"></output></div>
  <div class="lenses">
    <figure class="lens"><img id="lensA" alt="A 图局部"></figure>
    <figure class="lens"><img id="lensB" alt="B 图局部"></figure>
  </div>
  <button id="peak"></button>
  <p id="context"></p>
  <p>三帧沿同一路线采集，参考图使用每像素 1 个方向，含采样噪声。相机标识、抖动和绘制计数用于核对输入，未逐像素核对深度与速度附件。</p>
</article>
<aside>
  <div class="tag" id="tag"></div>
  <div id="rayChange"></div>
  <div class="row"><h2 style="margin:0">射线段变化</h2><small id="rayDelta"></small></div>
  <table><thead><tr><th>本帧工作量</th><th>A</th><th>B</th></tr></thead><tbody id="work"></tbody></table>
  <p>射线段包括可见性查询。候选数包含重复遍历。此处只衡量工作量，未计时。</p>
  <h2>显示误差 · RGB8</h2>
  <table><tbody id="errors"></tbody></table>
  <p id="criteria"></p><p id="failures" class="bad"></p>
  <h2>双算核验</h2>
  <table><thead><tr><th>本帧</th><th>全密度</th><th>共享</th></tr></thead><tbody id="audit"></tbody></table>
  <p id="auditNote"></p>
</aside>
</main>
<details id="details"><summary>原图、散列与采集记录</summary><pre id="proof"></pre>
  <a id="manifest" href="__MANIFEST__" target="_blank" rel="noopener">打开本地 SHA-256 清单 ↗</a>
</details>
<footer><span id="device"></span><span>仅覆盖第 898–900 帧，尚未验收长期时序稳定性。</span></footer>
<script type="application/json" id="data">__DATA__</script>
<script>
'use strict';
const $=id=>document.getElementById(id);
const data=JSON.parse($('data').textContent),assets=new URL('.', $('manifest').href);
const labels={full:'全密度 · 完整遮罩',alpha:'全密度 · 精简遮罩',shared:'共享 · 完整遮罩',both:'共享 · 精简遮罩'};
const checkNames={matchedInputs:'输入匹配',nonEmptyReadbacks:'图像内容',auditedMasks:'遮罩审计',fastCandidates:'精简候选',
 rgb8Exact:'逐像素一致',transportExact:'路径计数一致',quality:'显示误差',shared:'接收点共享',fewerTraced:'实追接收点减少',fewerRays:'射线减少'};
const stage=$('stage'),range=$('range'),count=n=>n.toLocaleString('zh-CN'),result=ok=>ok?'通过':'未通过';
const fixed=(x,n=3)=>x===null?'—':x.toFixed(n);
let api='dx12', pair='full-shared', index=0, zoom=0, focusX=1280,focusY=720, cx=1280,cy=720,drag=null;
function pressed(key,value){
  for(const el of document.querySelectorAll('[data-'+key+']'))el.setAttribute('aria-pressed',String(el.dataset[key]===String(value)));
}
function setStatus(id,label,ok){
  $(id).textContent=label+result(ok);
  $(id).className='status '+(ok?'ok':'bad');
}
function drawTable(id,rows){
  const body=$(id);
  body.replaceChildren();
  for(const [title,values,failed] of rows){
    const tr=document.createElement('tr'),th=document.createElement('th');
    th.scope='row';th.textContent=title;tr.append(th);
    for(const value of values){
      const td=document.createElement('td');
      td.textContent=value;
      if(failed)td.className='bad';
      tr.append(td);
    }
    body.append(tr);
  }
}
function inspect(x,y){
  focusX=Math.max(0,Math.min(2559,Math.floor(x)));
  focusY=Math.max(0,Math.min(1439,Math.floor(y)));
  $('coordinates').textContent='('+focusX+', '+focusY+')';
  for(const img of [$('lensA'),$('lensB')])
    img.style.transform='translate('+(-4*focusX-2)+'px,'+(-4*focusY-2)+'px)';
}
function fit(level,x,y){
  zoom=level;
  const {width:w,height:h}=stage.getBoundingClientRect();
  const clamp=(p,size,half)=>Math.min(size-half,Math.max(half,p));
  cx=level?clamp(x,2560,w/(2*level)):1280;
  cy=level?clamp(y,1440,h/(2*level)):720;
  for(const img of [$('left'),$('right')]){
    img.style.width=level?2560*level+'px':'100%';
    img.style.height=level?1440*level+'px':'100%';
    img.style.transform=level?'translate('+(w/2-cx*level)+'px,'+(h/2-cy*level)+'px)':'';
  }
  stage.classList.toggle('zoom',Boolean(level));
  $('hint').textContent=level?'拖动平移，滑杆调整分隔线。点击图名可打开原图。':'拖动白线对照画面。移动指针或轻触画面选择放大位置，点击图名可打开原图。';
  pressed('zoom',level);
}
function split(value){
  range.value=value;
  $('mask').style.clipPath='inset(0 '+(100-range.value)+'% 0 0)';
  $('edge').style.left=range.value+'%';
  $('edge').hidden=range.value==='0'||range.value==='100';
}
function work(record,arms){
  drawTable('work',[['射线段','rays'],['命中','hits'],['阴影射线','shadows'],['实追接收点','tracedReceivers'],
    ['共享接收点','sharedReceivers'],['遮罩候选','maskCandidates'],['精简候选','fastMaskCandidates'],['忽略候选','ignoredMaskCandidates']]
    .map(([title,k])=>[title,arms.map(arm=>count(record.runs[arm][index][k]))]));
  const controls=['compare','compare-shared'];
  const fields=controls.map(k=>record.controls[k][index]);
  drawTable('audit',[
    ['双算候选',controls.map(arm=>count(record.runs[arm][index].fastMaskCandidates))],
    ['相异像素',fields.map(f=>count(f.changed))],
    ['计数差异项',fields.map(f=>f.counters.length)],
    ['同密度校验',fields.map(f=>result(f.passed)),fields.some(f=>!f.passed)]
  ]);
  $('auditNote').textContent='双算组同时计算两种遮罩，并与同密度的完整遮罩对照。本帧双算组共享检验'+result(record.controls.density[index].passed)+'。';
}
function metrics(frame,same){
  const e=frame.error,v=e.values,g=e.gates,t=frame.temporal;
  const percent=(frame.rayFraction-1)*100;
  $('rayChange').textContent=(percent>0?'+':'')+fixed(percent,2)+'%';
  $('rayChange').className=percent>0?'bad':'ok';
  $('rayDelta').textContent='B − A   '+count(data.apis[api].runs[pair.split('-')[1]][index].rays-
    data.apis[api].runs[pair.split('-')[0]][index].rays);
  drawTable('errors',[
    ['相异像素',[count(e.differentPixels)],same&&e.differentPixels!==0],
    ['通道平均绝对差',[fixed(v.mae,4)],!g.mae],
    ['最大通道平均偏差绝对值',[fixed(v.maxBias,4)],!g.maxBias],
    ['最大通道差 P95 / P99',[v.p95+' / '+v.p99],!g.p95||!g.p99],
    ['差值 > 32',[count(e.outliers)+' · '+fixed(v.largeFraction*100,4)+'%'],!g.largeFraction],
    ['边缘平均绝对差',[fixed(e.edgeMae,4)]],
    ['峰值',[e.maxChannel]],
    ['相邻帧残差均值 / P99',[t?fixed(t.meanAbsRGB,4)+' / '+t.p99:'—']]
  ]);
  $('criteria').textContent=(same?'固定密度要求每个 RGB8 像素及光追与阴影计数一致。':
    '共享门槛要求平均绝对差 ≤ 1，最大平均偏差绝对值 ≤ 0.5，P95 ≤ 4，P99 ≤ 12，差值超过 32 的像素占比 ≤ 0.1%。')+
    '边缘取参考图相邻亮度差至少 12 的区域。时序残差使用固定屏幕坐标。';
  const failures=Object.keys(frame.checks).filter(k=>!frame.checks[k]).map(k=>checkNames[k]||k);
  $('failures').textContent=failures.length?'本帧未通过的项目有'+failures.join('、')+'。':'';
  $('peak').disabled=!frame.peak;
  $('peak').textContent=frame.peak?'定位峰值  ('+frame.peak.x+', '+frame.peak.y+')  ·  A  '+frame.peak.a.join(' ')+
    '  /  B  '+frame.peak.b.join(' '):'本帧两张原图的 RGB8 像素完全相同';
}
function render(){
  const record=data.apis[api],entry=record.pairs[pair],frame=entry.frames[index],arms=pair.split('-');
  const same=pair==='full-alpha'||pair==='shared-both';
  pressed('api',api);pressed('tick',frame.tick);pressed('pair',pair);
  setStatus('overall','后端全项',record.passed);
  setStatus('verdict','本帧',frame.passed);
  for(const el of document.querySelectorAll('[data-tick]')){
    const ok=entry.frames[Number(el.dataset.tick)-898].passed;
    el.textContent=el.dataset.tick+(ok?'':' ×');
    el.title=result(ok);
  }
  $('tag').textContent=(api==='dx12'?'DX12':'Vulkan')+'  /  '+frame.tick+'  /  本组三帧'+result(entry.passed);
  $('device').textContent=record.adapter+'  /  2560 × 1440  /  RGB8';
  $('context').textContent='Realtime · Direct · Deferred · 漫反射 GI · 1 spp。'+
    (same?'固定接收点密度，切换遮罩求值方式。':'固定遮罩求值方式，切换接收点共享。');
  $('fault').hidden=true;
  const proof=arms.map((arm,i)=>{
    const record=data.captures[api+'-'+arm+'-'+frame.tick],link=$(i?'b':'a');
    link.href=new URL(record.png,assets).href;
    link.textContent=(i?'B  ':'A  ')+labels[arm]+' ↗';
    for(const img of [$(i?'right':'left'),$(i?'lensB':'lensA')]){
      img.src=link.href;
      img.alt=link.textContent;
    }
    return link.textContent+'  /  '+record.run+'  /  Frame '+record.frame+'\n'+record.ppm+
      '\nPPM  '+record.imageSha256+'\nPNG  '+record.pngSha256;
  });
  $('proof').textContent=proof.join('\n\n')+'\n\nmanifest.json  '+data.manifestSha256+
    '\n输入差异  '+[...entry.inputDifferences,...frame.workDifferences,...frame.failedCounters].join('  ');
  work(record,arms);metrics(frame,same);
  fit(zoom,cx,cy);inspect(focusX,focusY);
}
function move(e){
  const r=stage.getBoundingClientRect();
  const scale=zoom||r.width/2560;
  if(drag&&drag.id===e.pointerId){
    if(drag.pan)fit(zoom,drag.cx+(drag.x-e.clientX)/zoom,drag.cy+(drag.y-e.clientY)/zoom);
    else split((e.clientX-r.left)/r.width*100);
  }
  inspect(cx+(e.clientX-r.left-r.width/2)/scale,cy+(e.clientY-r.top-r.height/2)/scale);
}
stage.onpointerdown=e=>{
  if(!e.isPrimary||e.button!==0)return;
  stage.setPointerCapture(e.pointerId);
  drag={x:e.clientX,y:e.clientY,id:e.pointerId,pan:zoom&&e.target!==$('edge'),cx,cy};
  move(e);
};
stage.onpointermove=move;
stage.onlostpointercapture=()=>{drag=null};
range.oninput=()=>split(range.value);
$('center').onclick=()=>split(50);
$('peak').onclick=()=>{
  const p=data.apis[api].pairs[pair].frames[index].peak;
  if(p){inspect(p.x,p.y);fit(4,p.x+.5,p.y+.5);split(50);stage.scrollIntoView({block:'nearest'});}
};
for(const img of document.images)img.onerror=()=>{$('fault').hidden=false};
for(const el of document.querySelectorAll('[data-api],[data-pair],[data-tick],[data-zoom]')){
  el.onclick=()=>{
    const d=el.dataset;
    if(d.zoom!==undefined){fit(Number(d.zoom),focusX+.5,focusY+.5);return}
    if(d.api)api=d.api;
    if(d.pair)pair=d.pair;
    if(d.tick)index=Number(d.tick)-898;
    render();
  };
}
window.onresize=()=>fit(zoom,cx,cy);
split(50);render();
</script>
</html>"""


if __name__ == "__main__":
    main()
