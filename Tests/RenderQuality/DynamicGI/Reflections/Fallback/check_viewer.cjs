// Isolated, offline browser check. No user windows or network.
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL, fileURLToPath} = require('node:url');
const {createHash} = require('node:crypto');
const assert = require('node:assert/strict');
const {chromium} = require(require.resolve('playwright', {paths: [process.cwd(),
  path.join(require('node:os').homedir(),'.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));
const tag=process.argv[2];
assert.ok(tag && /^[a-z][a-z0-9-]{0,30}$/.test(tag));
const entry=path.resolve('ArchitectureReview/RoomRetrace.html');
const root=path.resolve('build/G3',tag);
const sha=file=>createHash('sha256').update(fs.readFileSync(file)).digest('hex');
const result=path.resolve('build/G3/contact-proof/result.json');
const report=JSON.parse(fs.readFileSync(result,'utf8'));
assert.equal(report.html,sha(entry));
assert.equal(report.verified,true);
const verified=new Map(Object.values(report.images).map(r=>[path.resolve(r.path),r.sha256]));
assert.equal(verified.size,16);
fs.mkdirSync(root);
(async()=>{
  const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
  const views=[];
  try{
    for(const width of [1440,390,320]){
      const page=await browser.newPage({viewport:{width,height:970}});
      const errors=[];
      page.on('pageerror',e=>errors.push(e.message));
      page.on('requestfailed',r=>errors.push(r.url()));
      await page.route(/^https?:/,route=>route.abort());
      await page.goto(pathToFileURL(entry).href);
      const seen=new Set();
      const choose=(id,value)=>page.locator('#'+id+' [value="'+value+'"]').click();
      let count=0;
      for(const api of ['dx12','vulkan']){
        await choose('api',api);
        for(const mode of ['short','long','120','360']){
          await choose('mode',mode);
          const data=report.data[api][mode];
          const fixed=['short','long'].includes(mode);
          assert.equal(await page.locator('#lens').isVisible(),fixed);
          for(const lens of fixed?['hearth','mirror','full']:['full']){
            if(fixed)await choose('lens',lens);
            const state=await page.evaluate(async()=>{
              const images=[...document.images];
              await Promise.all(images.map(im=>im.decode()));
              return {overflow:document.documentElement.scrollWidth>innerWidth,
                      status:document.getElementById('status').hidden,
                      api:document.querySelector('#api button[aria-pressed=true]').value,
                      mode:document.querySelector('#mode button[aria-pressed=true]').value,
                      files:images.map(im=>[im.src,im.naturalWidth,im.naturalHeight,
                        im.getBoundingClientRect().width/im.parentElement.getBoundingClientRect().width]),
                      links:['openCopy','openTrace','evidence'].map(k=>document.getElementById(k).href)};
            });
            assert.equal(state.overflow,false);
            assert.equal(state.status,true);
            assert.deepEqual([state.api,state.mode],[api,mode]);
            const expected=[data.copy,data.trace,data.evidence].map(u=>new URL(u,pathToFileURL(entry)).href);
            assert.deepEqual(state.links,expected);
            assert.ok(fs.existsSync(fileURLToPath(state.links[2])));
            for(const [i,[url,w,h,scale]] of state.files.entries()){
              assert.equal(url,expected[i]);
              assert.deepEqual([w,h],[2560,1440]);
              assert.ok(Math.abs(scale-2560/({hearth:560,mirror:256,full:2560})[lens])<.002);
              const file=fileURLToPath(url);
              if(!seen.has(file))assert.equal(sha(file),verified.get(file));
              seen.add(file);
            }
            if(api==='dx12'&&mode==='short'&&lens==='hearth')
              await page.screenshot({path:path.join(root,'room-'+width+'.png'),fullPage:true});
            count++;
          }
        }
      }
      await page.locator('#mode button[value="long"]').focus();
      await page.keyboard.press('Enter');
      assert.equal(await page.locator('#lens button[value="mirror"]').getAttribute('aria-pressed'),'true');
      assert.equal(seen.size,16);
      assert.deepEqual(errors,[]);
      views.push({width,count,images:seen.size,screenshot:sha(path.join(root,'room-'+width+'.png'))});
      await page.close();
    }
    fs.writeFileSync(path.join(root,'result.json'),JSON.stringify({passed:true,views,html:sha(entry),data:sha(result),
      script:sha(__filename)},null,2),{flag:'wx'});
    console.log('Verified all optical controls, local links and 16 native images per viewport.',views.map(v=>v.width));
  }finally{await browser.close()}
})().catch(e=>{console.error(e);process.exitCode=1});
