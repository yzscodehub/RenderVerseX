// Validate the exported offline page against the original reports, including failed pairs.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const {createHash} = require('node:crypto')
const {pathToFileURL} = require('node:url')
const {chromium} = require('playwright')
const source = path.resolve('ArchitectureReview/SceneTiming.html')
const url = pathToFileURL(source).href
const out = path.resolve(process.argv[2])
const bytes = fs.readFileSync(source)
assert.deepEqual(bytes,fs.readFileSync('build/RVXBatch01/time56-viewer.html'))
const digest = b => createHash('sha256').update(b).digest('hex')
const data = JSON.parse(bytes.toString().match(/<script type="application\/json" id="evidence">(.+?)<\/script>/s)[1])
const roles = ['a1','b1','b2','a2']
const prefixes = ['time56','timeuv56','timevis56']
const scenes = ['authored-living-room','roadside-station','rainfall-gorge','bistro-showcase']
const fields = [['p95','fps'],['total','trace','total95','trace95'],['total','trace','total95','trace95']]
const sample = (run,field) => {
  if(field==='fps')return run.meanFps
  if(field==='p95')return run.presentMs.p95
  return run.timing[field.replace('95','')][field.endsWith('95')?'p95Ms':'p50Ms']
}
const signed = v => (v>0?'+':'')+v.toFixed(3)
assert.deepEqual(data.studies.map(x=>x.id),prefixes)
const expected = []
for(const [i,prefix] of prefixes.entries()){
  const raw=fs.readFileSync('build/RVXBatch01/'+prefix+'-cost.json')
  const report=JSON.parse(raw)
  const short=data.studies[i]
  assert.equal(short.digest,digest(raw))
  assert.equal(short.passed,report.passed)
  assert.equal(short.missed,report.budgetMisses.length)
  assert.equal(short.matched,report.controlsMatched)
  assert.equal(short.optical,report.opticalPassed)
  assert.equal(short.visibility,report.visibilityPassed??null)
  assert.deepEqual(short.opticalFailures,Object.entries(report.optical).flatMap(([api,x])=>
    Object.keys(x.shots).filter(k=>!x.shots[k].passed).map(shot=>({api,shot}))))
  assert.equal(short.groups.length,12)
  for(let lane=0;lane<3;lane++){
    const mode=lane?'profile':'motion'
    const backend=lane===2?'vulkan':'dx12'
    for(const [scene,name] of scenes.entries()){
      const key=mode+'-'+name+'-'+backend
      const sourceGroup=report.groups[key]
      const displayed=short.groups.find(x=>x.scene===name&&x.api===backend&&x.mode===mode)
      assert.equal(displayed.matched,sourceGroup.controlsMatched)
      assert.deepEqual(displayed.images,sourceGroup.optical)
      assert.deepEqual(displayed.runs.map(r=>r.role),roles)
      assert.deepEqual(displayed.runs.map(r=>r.digest),roles.map(k=>sourceGroup.runs[k].summarySha256))
      assert.deepEqual(displayed.pairs.map(p=>p.matched),displayed.pairs.map(p=>sourceGroup.comparisons[p.name].matched))
      for(const field of fields[lane]){
        const values=roles.map(r=>sample(sourceGroup.runs[r],field))
        expected.push({i,lane,scene,field,matched:displayed.matched,
          labels:displayed.runs.map(r=>r.label),
          values:values.map(x=>x.toFixed(field==='fps'?2:3)),
          changes:[signed(values[1]-values[0]),signed(values[2]-values[3])]})
      }
    }
  }
}
assert.equal(expected.length,120)
assert.ok(out.startsWith(path.resolve('build/RVXBatch01')+path.sep))
assert.ok(!fs.existsSync(out),'Choose a new directory for each recorded run')
;(async()=>{
  const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']})
  const widths=[], images=[]
  try{
    for(const width of [1440,390,320]){
      const context=await browser.newContext({offline:true,viewport:{width,height:960}})
      const page=await context.newPage()
      const errors=[]
      page.on('pageerror',err=>errors.push(err.message))
      page.on('request',req=>{if(req.url()!==url)errors.push(req.url())})
      await page.goto(url)
      const summaries=await page.evaluate(items=>{
        const selector=x=>document.querySelector(x)
        const nodes=x=>Array.from(document.querySelectorAll(x))
        const check=[]
        let maxOverflow=0
        for(const c of items){
          selector('#study [data-value="'+c.i+'"]').click()
          selector('#domain [data-value="'+c.lane+'"]').click()
          selector('#metric [data-value="'+c.field+'"]').click()
          nodes('#chart button')[c.scene].click()
          const card='#chart [aria-pressed=true] '
          const content=nodes(card+'.series')
          document.getElementById('source').open=true
          maxOverflow=Math.max(maxOverflow,document.documentElement.scrollWidth-window.innerWidth,
            ...nodes('.box,table').map(x=>x.scrollWidth-x.clientWidth))
          check.push({
            labels:content.map(x=>x.dataset.label),values:content.map(x=>x.querySelector('b').textContent),
            changes:nodes('#deltas b').map(x=>x.textContent.split(' ')[0]),
            matched:!selector('#matched').classList.contains('bad'),
            count:nodes('#runs tbody tr').length,pairs:nodes('#pairs tbody tr').length,
            pins:nodes('#pins article').length
          })
        }
        return {check,maxOverflow}
      },expected)
      assert.equal(summaries.check.length,expected.length)
      for(const [n,view] of summaries.check.entries()){
        const {labels,values,changes,matched}=expected[n]
        assert.deepEqual(view,{labels,values,changes,matched,count:4,pairs:6,pins:5})
      }
      assert.deepEqual(errors,[])
      assert.ok(summaries.maxOverflow<=1,'overflow '+width+' / '+summaries.maxOverflow)
      await page.reload()
      const shot=await page.screenshot({fullPage:true})
      images.push([width,shot])
      widths.push({width,checks:expected.length,maxOverflow:summaries.maxOverflow,sha256:digest(shot)})
      await context.close()
    }
  } finally {await browser.close()}
  const result={schema:'RVX.TimingReviewBrowser.v1',pageSha256:digest(bytes),widths,offline:true,passed:true}
  fs.mkdirSync(out)
  for(const [width,shot] of images)fs.writeFileSync(path.join(out,width+'.png'),shot,{flag:'wx'})
  fs.writeFileSync(path.join(out,'report.json'),JSON.stringify(result,null,2),{flag:'wx'})
  process.stdout.write(JSON.stringify(result)+'\n')
})().catch(error=>{console.error(error);process.exitCode=1})
