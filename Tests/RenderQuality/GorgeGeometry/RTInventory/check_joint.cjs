// Local Chromium only. Test pinned frame identities and every comparison mode.
const fs=require('node:fs');
const path=require('node:path');
const assert=require('node:assert/strict');
const {pathToFileURL,fileURLToPath}=require('node:url');
const {createHash}=require('node:crypto');
const {chromium}=require(require.resolve('playwright',{paths:[process.cwd(),
  path.join(require('node:os').homedir(),'.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));
const tag=process.argv[2];
assert.match(tag,/^[a-z][a-z0-9-]{0,32}$/);
const root=path.resolve('build/N0',tag);
const source=path.resolve('build/N0/joint-display/result.json');
const entry=path.resolve('ArchitectureReview/GorgeJoint.html');
const hash=file=>createHash('sha256').update(fs.readFileSync(file)).digest('hex');
const receipt=JSON.parse(fs.readFileSync(source,'utf8'));
assert.ok(receipt.passed&&receipt.html===hash(entry));
const urls=new Map(Object.values(receipt.images).map(r=>[path.resolve(r.path),r.png]));
const names={lighting:['source-off','source-on'],both:['stream-off','stream-on'],
             geometry:['source-off','stream-off'],stream:['source-on','stream-on']};
fs.mkdirSync(root);
(async()=>{
  const b=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
  const reports=[];
  try{
    for(const width of [1440,390,320]){
      const page=await b.newPage({viewport:{width,height:1024}});
      const errors=[];
      page.on('pageerror',e=>errors.push(e.message));
      await page.route(/^https?:/,r=>{errors.push(r.request().url());return r.abort()});
      await page.goto(pathToFileURL(entry).href);
      const clicked=async(id,value)=>page.locator('#'+id+' [value="'+value+'"]').click();
      const seen=new Set();
      let actions=0;
      for(const view of ['900','hero','forest','898','899']){
        await clicked('view',view);
        const doc=receipt.data[view];
        assert.equal(await page.locator('#pair button:visible').count(),doc.saved?4:1);
        for(const mode of doc.saved?Object.keys(names):['lighting']){
          await clicked('pair',mode);
          const data=await page.evaluate(async()=>{
            await Promise.all([...document.images].map(im=>im.decode()));
            const q=id=>document.getElementById(id);
            return {files:['base','result'].map(k=>[q(k).src,q(k).naturalWidth,q(k).naturalHeight]),
              links:['leftPng','rightPng','evidence'].map(k=>q(k).href),
              active:document.querySelector('#pair button[aria-pressed=true]').value,
              overflow:document.documentElement.scrollWidth>innerWidth,metric:q('valueA').textContent};
          });
          assert.equal(data.active,mode);assert.equal(data.overflow,false);
          const geometry=mode==='geometry'||mode==='stream';
          assert.equal(data.metric,geometry?'0':doc.changed.toLocaleString('en-US'));
          const expected=names[mode].map(key=>new URL(doc.frames[key],pathToFileURL(entry)).href);
          assert.deepEqual(data.links.slice(0,2),expected);
          assert.ok(fs.existsSync(fileURLToPath(data.links[2])));
          assert.equal(expected[0]===expected[1],geometry);
          for(const [i,[url,w,h]] of data.files.entries()){
            assert.deepEqual([url,w,h],[expected[i],2560,1440]);
            const file=fileURLToPath(url);
            if(!seen.has(file))assert.equal(hash(file),urls.get(file));
            seen.add(file);
          }
          actions++;
        }
      }
      await clicked('view','900');await clicked('pair','both');
      await page.locator('#range').focus();
      await page.keyboard.press('Home');
      assert.equal(await page.locator('#range').inputValue(),'0');
      await page.keyboard.press('ArrowRight');
      assert.equal(await page.locator('#stage').evaluate(e=>e.style.getPropertyValue('--split')),'1%');
      await page.locator('#range').evaluate(e=>{e.value=46;e.dispatchEvent(new Event('input'));e.blur()});
      await page.evaluate(()=>Promise.all([...document.images].map(im=>im.decode())));
      const file=path.join(root,'gorge-'+width+'.png');
      await page.screenshot({path:file,fullPage:true});
      assert.equal(seen.size,urls.size);
      assert.deepEqual(errors,[]);
      reports.push({width,actions,images:seen.size,screenshot:hash(file)});
      await page.close();
    }
    fs.writeFileSync(path.join(root,'result.json'),JSON.stringify({passed:true,html:hash(entry),views:reports,
      export:hash(source),script:hash(__filename)},null,2),{flag:'wx'});
    console.log('All local optical comparisons and slider controls verified.');
  }finally{await b.close()}
})().catch(e=>{console.error(e);process.exitCode=1});
