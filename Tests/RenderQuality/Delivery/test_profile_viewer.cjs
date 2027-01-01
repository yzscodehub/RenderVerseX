// Offline regression. Read the decoded pixels back from the actual canvas.
const assert = require('node:assert/strict')
const fs = require('node:fs')
const path = require('node:path')
const {pathToFileURL,fileURLToPath} = require('node:url')
const {createHash} = require('node:crypto')
const {chromium} = require('playwright')
const base=path.resolve('build/RVXBatch01/gallery56d-view')
const pagePath=path.resolve('ArchitectureReview/SceneProfiles.html')
const file=fs.readFileSync(pagePath)
assert.deepEqual(file,fs.readFileSync(path.join(base,'index.html')))
const input=JSON.parse(file.toString().match(/<script type="application\/json" id="evidence">(.+?)<\/script>/s)[1])
const sha=data=>createHash('sha256').update(data).digest('hex')
assert.equal(input.items.length,40)
assert.equal(input.summary.imageCount,40)
assert.equal(input.summary.bandEndpoints,4)
assert.equal(input.visualApproval,false)
assert.equal(input.summary.processes,64)
assert.equal(input.summary.frames,19200)
const out=path.resolve(process.argv[2])
assert.equal(path.dirname(out),path.dirname(base))
assert.ok(!fs.existsSync(out))
fs.mkdirSync(out)
const fromBrowser=(url)=>path.normalize(fileURLToPath(url))
const allowed=new Set([pagePath,path.join(base,'index.html'),...input.items.map(x=>path.join(base,'rgb',x.sha+'.js'))])
const scenes=[...new Set(input.items.map(v=>v.scene))]
assert.equal(scenes.length,4)
const profiles={rt:'capture-realtime',cine:'capture-cinematic',uhd1:'uhd-spp1',uhd:'uhd-pair',uhd4:'uhd-spp4'}
const controls=async (page,action)=>{
  const old=await page.locator('body').getAttribute('data-ready')
  await action()
  await page.waitForFunction(value=>(document.body.dataset.ready&&document.body.dataset.ready!==value)||document.querySelector('#verified').dataset.state==='error',old)
  assert.equal(await page.locator('#verified').getAttribute('data-state'),'ok')
}
const checks=[],screens=[],widths=[]
;(async()=>{
  const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']})
  try{
    for(const width of [1536,780,390,320]){
      const context=await browser.newContext({offline:true,viewport:{width,height:width===1536?1000:915}})
      const page=await context.newPage()
      const errors=[]
      page.on('pageerror',err=>errors.push(err.message))
      page.on('request',req=>{try{if(!allowed.has(fromBrowser(req.url())))errors.push(req.url())}catch{errors.push(req.url())}})
      const url=pathToFileURL(width===780?path.join(base,'index.html'):pagePath).href
      await page.goto(url)
      await page.waitForFunction(()=>document.querySelector('#verified').dataset.state!=='busy')
      assert.equal(await page.locator('#verified').getAttribute('data-state'),'ok')
      for(const flag of ['controlsMatched','endpointExact','memoryComplete']){
        const badge=page.locator('[data-flag="'+flag+'"]')
        assert.ok(await badge.isVisible())
        assert.equal(await badge.getAttribute('data-ok'),String(input.summary[flag]))
      }
      const grab=async name=>{
        const where=path.join(out,name+'.png')
        await page.screenshot({path:where})
        screens.push({name,width,sha256:sha(fs.readFileSync(where))})
      }
      await grab('overview-'+width)
      const noOverflow=async()=>{
        const extra=await page.evaluate(()=>document.documentElement.scrollWidth-innerWidth)
        assert.ok(extra<=1,'width '+width+' overflow '+extra)
      }
      await noOverflow()
      const box=await page.locator('#frame').boundingBox()
      await page.mouse.move(box.x+box.width*.5,box.y+box.height*.5)
      await page.mouse.down()
      await page.mouse.move(box.x+box.width*.70,box.y+box.height*.5)
      await page.mouse.up()
      assert.ok(Math.abs(parseFloat(await page.locator('#slider').inputValue())-70)<1)
      await page.locator('[data-zoom="4"]').click()
      await page.locator('[data-mode="diff"]').click()
      assert.ok(await page.locator('#layerD').isVisible())
      assert.ok(await page.evaluate(()=>{
        const read=id=>document.querySelector(id).getContext('2d').getImageData(730,185,96,96).data
        const a=read('#layerA'),b=read('#layerB'),c=read('#layerD')
        return c.every((v,i)=>i%4===3?v===255:v===Math.min(255,4*Math.abs(a[i]-b[i])))
      }))
      await page.locator('#reset').click()
      if(width===1536){
        assert.deepEqual(await page.evaluate(()=>{
          const item=selected('B')
          const previous=item.clocks.usage
          item.clocks.usage=0
          facts([selected('A'),selected('B')])
          const zero=document.querySelector('#metrics div:last-child dd:last-child').textContent
          item.clocks.usage=null
          facts([selected('A'),selected('B')])
          const missing=document.querySelector('#metrics div:last-child dd:last-child').textContent
          item.clocks.usage=previous
          facts([selected('A'),selected('B')])
          return [zero,missing]
        }),['0.00','—'])
      }
      if(width===1536){
        for(const item of input.items){
          const tab=page.locator('[data-scene="'+item.scene+'"]')
          if(await tab.getAttribute('aria-pressed')!=='true')await controls(page,()=>tab.click())
          for(const [key,value]of [['#apiA',item.api],['#profileA',item.profile]]){
            if(await page.locator(key).inputValue()!==value)await controls(page,()=>page.selectOption(key,value))
          }
          const result=await page.evaluate(()=>{
            const canvas=document.getElementById('layerA')
            const w=canvas.width,h=canvas.height,ctx=canvas.getContext('2d')
            const samples=[[0,0],[w-1,h-1],[Math.floor(w*.613),Math.floor(h*.39)],[w/2,h/2]]
            return {w,h,sha:canvas.dataset.source,samples:samples.map(([x,y])=>({x,y,rgb:[...ctx.getImageData(x,y,1,1).data].slice(0,3)}))}
          })
          assert.equal(result.w,item.width);assert.equal(result.h,item.height);assert.equal(result.sha,item.sha)
          const role=profiles[item.profile]
          assert.ok(role)
          const raw=fs.readFileSync(path.resolve('build/win_x64_release/RealScene/Captures/gallery56d-'+role+'-'+item.api,item.scene+'-deferred.ppm'))
          assert.equal(sha(raw),item.sha)
          for(const s of result.samples){
            const pos=item.head+(s.y*item.width+s.x)*3
            assert.deepEqual(s.rgb,[...raw.subarray(pos,pos+3)])
          }
          assert.equal(await page.locator('[data-mode="diff"]').isDisabled(),item.width!==2560)
          const audit=page.locator('#audit > .evidence').first()
          const clocks=item.profile==='cine'||item.profile==='uhd'
          const listed=await audit.locator('li[data-run]').evaluateAll(rows=>rows.map(r=>r.dataset.run))
          assert.equal(Boolean(item.clocks),clocks)
          if(clocks){
            assert.equal(item.clocks.samples,2)
            assert.equal(new Set(listed).size,4)
            assert.deepEqual(listed,item.clocks.runs.map(r=>r.run))
            for(const row of item.clocks.runs){
              assert.match(row.launchSha256,/^[0-9a-f]{64}$/)
              assert.match(row.frameSeriesSha256,/^[0-9a-f]{64}$/)
              assert.ok((await audit.textContent()).includes(row.frameSeriesSha256))
            }
          }else{
            assert.equal(listed.length,0)
            assert.equal(await page.locator('#metrics div:first-child dd').first().textContent(),'—')
          }
          const banded=item.api==='vulkan'&&item.profile==='uhd4'
          assert.equal(Boolean(item.traceBands),banded)
          assert.equal(Boolean(item.queueSegments),banded)
          assert.equal(await audit.locator('[data-band-count="8"]').count(),banded?1:0)
          if(banded){
            assert.deepEqual([item.traceBands.frame,item.traceBands.rows,item.traceBands.pixels],
                             [item.frame,2160,8294400])
            assert.ok(Number.isSafeInteger(item.queueSegments.groups)&&item.queueSegments.groups>=1)
            assert.equal(item.queueSegments.completed,item.queueSegments.groups*8)
            assert.equal(Object.values(item.queueSegments.routes).reduce((sum,count)=>sum+count,0),
                         item.queueSegments.completed)
          }
          await noOverflow()
          checks.push({id:item.run,sha256:result.sha,pixels:result.samples.length})
          if(item.profile==='uhd'&&item.api==='vulkan')await grab('source-'+item.scene)
        }
      }
      // Exercise a same-extent sample-count comparison, then change one side
      // to 2K while the difference view is active.
      if(await page.locator('#profileA').inputValue()!=='uhd1')
        await controls(page,()=>page.selectOption('#profileA','uhd1'))
      await controls(page,()=>page.selectOption('#profileB','uhd4'))
      await page.locator('[data-mode="diff"]').click()
      assert.ok(await page.locator('#layerD').isVisible())
      assert.ok(await page.evaluate(()=>{
        const read=id=>document.querySelector(id).getContext('2d').getImageData(1001,587,32,32).data
        const a=read('#layerA'),b=read('#layerB'),d=read('#layerD')
        return d.every((v,i)=>i%4===3?v===255:v===Math.min(255,4*Math.abs(a[i]-b[i])))
      }))
      await controls(page,()=>page.selectOption('#profileB','cine'))
      assert.ok(await page.locator('[data-mode="diff"]').isDisabled())
      assert.ok(await page.locator('#layerD').isHidden())
      assert.equal(await page.locator('[data-mode="split"]').getAttribute('aria-pressed'),'true')
      const prior=await page.locator('#layerA').getAttribute('data-source')
      await controls(page,()=>page.locator('#swap').click())
      assert.equal(await page.locator('#layerB').getAttribute('data-source'),prior)
      await page.locator('#details summary').click()
      assert.ok(await page.locator('#audit').isVisible())
      await noOverflow()
      if(width===390){
        // Spoof a wrong image height and integrity tag in this ephemeral DOM only.
        await page.evaluate(()=>{
          const changed=selected('A')
          changed.height++
          cache.delete(changed.sha)
          return load()
        })
        assert.equal(await page.locator('#verified').getAttribute('data-state'),'error')
        assert.equal(await page.locator('body').getAttribute('data-ready'),null)
        for(const id of ['sampleA','sampleB','errorValue'])assert.equal(await page.locator('#'+id).textContent(),'—')
        await page.evaluate(()=>{selected('A').height--;return load()})
        assert.equal(await page.locator('#verified').getAttribute('data-state'),'ok')
        await page.evaluate(()=>{
          const changed=selected('A')
          changed.sha='a'.repeat(64)
          return load()
        })
        assert.equal(await page.locator('#verified').getAttribute('data-state'),'error')
        assert.equal(await page.locator('#layerA').getAttribute('data-source'),null)
        const deliberatelyMissing=path.join(base,'rgb','a'.repeat(64)+'.js')
        assert.ok(errors.length===1&&fromBrowser(errors[0])===deliberatelyMissing)
        errors.pop()
      }
      assert.deepEqual(errors,[])
      widths.push(width)
      await context.close()
    }
  }finally{await browser.close()}
  assert.equal(checks.length,40)
  const summary={schema:'RVX.NativeImageReviewChecks.v1',passed:true,offline:true,
      viewerSha256:sha(file),widths,pixelChecks:checks.reduce((n,c)=>n+c.pixels,0),checks,screens}
  fs.writeFileSync(path.join(out,'report.json'),JSON.stringify(summary,null,2)+'\n',{flag:'wx'})
  console.log('Verified all 40 tagged canvases, exact sample pixels and the four offline widths.')
})().catch(err=>{console.error(err);process.exitCode=1})
