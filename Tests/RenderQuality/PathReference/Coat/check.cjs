const fs=require('node:fs'),path=require('node:path'),assert=require('node:assert/strict');
const {pathToFileURL,fileURLToPath}=require('node:url');
const {createHash}=require('node:crypto');
const {chromium}=require(require.resolve('playwright',{paths:[process.cwd(),
    path.join(require('node:os').homedir(),'.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));
const tag=process.argv[2];
assert.match(tag,/^[a-z][a-z0-9-]{0,30}$/);
const file=path.resolve('ArchitectureReview/RoomClearcoat.html');
const hash=p=>createHash('sha256').update(fs.readFileSync(p)).digest('hex');
const out=path.resolve('build/Reference',tag);
const receipt=JSON.parse(fs.readFileSync('build/Reference/coat-display/result.json','utf8'));
assert.ok(receipt.passed&&receipt.html===hash(file));
fs.mkdirSync(out);
(async()=>{
  const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
  const result={passed:false,html:hash(file),script:hash(__filename),views:[]};
  try{
    for(const width of [1440,390,320]){
      const page=await browser.newPage({viewport:{width,height:970}});
      const errors=[];
      const seen=new Set();
      page.on('pageerror',e=>errors.push(e.message));
      await page.route(/^https?:/,r=>{errors.push(r.request().url());return r.abort()});
      await page.goto(pathToFileURL(file).href);
      const data=JSON.parse(await page.locator('#results').textContent());
      for(const api of ['dx12','vulkan']){
        await page.locator('#api [value="'+api+'"]').click();
        for(const seed of ['2603','2617']){
          await page.selectOption('#seed',seed);
          const state=await page.evaluate(async()=>{
            await Promise.all([...document.images].map(im=>im.decode()));
            const q=id=>document.getElementById(id);
            return {pics:['before','after'].map(id=>[q(id).src,q(id).naturalWidth,q(id).naturalHeight]),
              links:[...document.links].map(a=>a.href),overflow:document.documentElement.scrollWidth>innerWidth,
              cells:[...q('rows').rows].map(r=>r.cells[2].textContent)};
          });
          assert.ok(!state.overflow);
          for(const name of state.links)assert.ok(fs.statSync(fileURLToPath(name)).isFile());
          const pair=data[api][seed];
          for(const [i,k] of ['stock','candidate'].entries()){
            const url=new URL(pair[k].url,pathToFileURL(file)).href;
            assert.deepEqual(state.pics[i],[url,2560,1440]);
            assert.ok(state.links.includes(url));
            const local=fileURLToPath(url);
            assert.equal(hash(local),receipt.images[path.basename(local)]);
            seen.add(url);
          }
          assert.deepEqual(state.cells,['leftGloss','rightGloss','wood','sofa','glass'].map(k=>pair.candidate.metrics[k].mean.toFixed(1)));
        }
      }
      await page.locator('#modes button[value="0"]').click();
      assert.equal(await page.locator('#slider').inputValue(),'0');
      await page.locator('#slider').press('ArrowRight');
      assert.equal(await page.locator('#stage').evaluate(el=>el.style.getPropertyValue('--split')),'1%');
      await page.locator('#modes button[value="46"]').click();
      await page.locator('#fit').click();
      assert.equal(await page.locator('#fit').getAttribute('aria-pressed'),'true');
      assert.equal(seen.size,8);
      assert.deepEqual(errors,[]);
      const name='review-'+width+'.png';
      await page.screenshot({path:path.join(out,name),fullPage:true});
      result.views.push({width,images:seen.size,name,sha256:hash(path.join(out,name))});
      await page.close();
    }
    result.passed=true;
  } finally {
    await browser.close();
    fs.writeFileSync(path.join(out,'result.json'),JSON.stringify(result,null,2),{flag:'wx'});
  }
})().catch(e=>{console.error(e);process.exitCode=1});
