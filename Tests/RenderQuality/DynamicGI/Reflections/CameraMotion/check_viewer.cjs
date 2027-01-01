// The page is entirely local. Do not allow it to depend on a web server.
const fs=require('node:fs');
const path=require('node:path');
const {createHash}=require('node:crypto');
const {pathToFileURL}=require('node:url');
const assert=require('node:assert/strict');
const {chromium}=require(require.resolve('playwright',{paths:[process.cwd(),
  path.join(require('node:os').homedir(),'.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));
const tag=process.argv[2];
assert.ok(tag && /^[a-z][a-z0-9-]{0,40}$/.test(tag));
const dir=path.resolve('build/G3',tag);
const file=path.resolve('ArchitectureReview/MovingRoom.html');
const sha=name=>createHash('sha256').update(fs.readFileSync(name)).digest('hex');
fs.mkdirSync(dir);
(async()=>{
  const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
  const observations=[];
  try{
    for(const width of [1440,390,320]){
      const page=await browser.newPage({viewport:{width,height:960},reducedMotion:'reduce'});
      const errors=[];
      page.on('pageerror',e=>errors.push(e.message));
      await page.route(/^https?:/,r=>{errors.push(r.request().url());return r.abort()});
      await page.goto(pathToFileURL(file).href);
      await page.waitForSelector('#rows tr',{timeout:4000});
      const ready=()=>page.evaluate(()=>Promise.all([...document.images].map(i=>i.decode())));
      const pick=(id,value)=>page.locator('#'+id+' [value="'+value+'"]').click();
      const shot=async name=>{
        await ready();
        const output=path.join(dir,name+'-'+width+'.png');
        await page.screenshot({path:output,fullPage:true});
        return sha(output);
      };
      const overview=await shot('room');
      let states=0;
      for(const api of ['dx12','vulkan']){
        await pick('api',api);
        const evidence=await page.locator('#evidence').getAttribute('href');
        assert.match(evidence,/^\.\.\/build\/G3\/matrix-[a-z0-9-]+\/result\.json$/);
        const raw=path.resolve(path.dirname(file),evidence);
        const data=JSON.parse(fs.readFileSync(raw,'utf8'));
        assert.equal(data.backend,api);
        assert.equal(await page.locator('#fingerprint').innerText(),sha(raw).slice(0,12));
        for(const tick of [120,360]){
          await pick('tick',tick);
          const pose=data.poses.find(v=>v.tick===tick);
          for(const [id,key] of [['oldCount','ordinaryReused'],['newCount','wideReused']]){
            assert.equal(await page.locator('#'+id).innerText(),pose.history[key].toLocaleString('zh-CN'));
          }
          assert.equal(await page.locator('#rows tr').count(),6);
          assert.equal(await page.locator('.fail').count(),new Set(pose.camera.scores.flatMap(s=>s.rejected)).size);
          for(const mode of ['full','detail','age']){
            await pick('mode',mode);await ready();
            assert.equal(await page.locator('#mode [aria-pressed=true]').getAttribute('value'),mode);
            const ui=await page.evaluate(()=>({
              distinct:document.images[0].src!==document.images[1].src,
              valid:[...document.images].every(i=>i.complete && i.naturalWidth===i.naturalHeight*16/9),
              overflow:document.documentElement.scrollWidth-innerWidth,w:document.images[0].naturalWidth
            }));
            assert.deepEqual(ui,{distinct:true,valid:true,overflow:0,w:mode==='detail'?640:1280});
            ++states;
          }
        }
      }
      const slider=page.locator('#slider');
      await slider.press('Home');await slider.press('ArrowRight');
      assert.equal(await page.locator('#stage').evaluate(x=>x.style.getPropertyValue('--cut')),'1%');
      await slider.press('End');
      assert.equal(await slider.inputValue(),'100');
      await slider.press('Home');
      for(let n=0;n<5;++n)await slider.press('PageUp');
      const age=await shot('age');
      assert.deepEqual(errors,[]);
      observations.push({width,states,errors,overview,age});
      await page.close();
    }
  } finally {await browser.close()}
  fs.writeFileSync(path.join(dir,'result.json'),JSON.stringify({sha256:sha(file),observations},null,2));
})().catch(error=>{console.error(error);process.exitCode=1});
