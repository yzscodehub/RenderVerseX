const fs=require('node:fs'),path=require('node:path'),assert=require('node:assert/strict');
const {pathToFileURL,fileURLToPath}=require('node:url');
const {createHash}=require('node:crypto');
const {chromium}=require(require.resolve('playwright',{paths:[process.cwd(),
  path.join(require('node:os').homedir(),'.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));
const tag=process.argv[2], file=path.resolve('ArchitectureReview/RoomHybrid.html');
assert.match(tag,/^[a-z][a-z0-9-]{0,30}$/);
const hash=p=>createHash('sha256').update(fs.readFileSync(p)).digest('hex');
const root=path.resolve('build/Reference',tag), receipt=JSON.parse(fs.readFileSync('build/Reference/hybrid-publish/result.json','utf8'));
assert.ok(receipt.passed&&receipt.html===hash(file));
fs.mkdirSync(root);
(async()=>{
  const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
  const result={passed:false,html:hash(file),script:hash(__filename),views:[]};
  try{
    for(const width of [1440,390]){
      const page=await browser.newPage({viewport:{width,height:950}});
      const errors=[];
      page.on('pageerror',e=>errors.push(e.message));
      await page.route(/^https?:/,r=>{errors.push(r.request().url());return r.abort()});
      await page.goto(pathToFileURL(file).href);
      const inspect=async()=>{
        const state=await page.evaluate(async()=>{
          await Promise.all([...document.images].map(im=>im.decode()));
          const q=id=>document.getElementById(id);
          return {width:document.documentElement.scrollWidth,warning:q("warning").textContent,
            src:[q("left"),q("right")].map(i=>[i.src,i.naturalWidth,i.naturalHeight]),
            links:[...document.links].map(a=>a.href),size:q("stats").childElementCount};
        });
        assert.ok(state.width<=width);assert.equal(state.warning,"");
        for(const url of state.links)assert.ok(fs.statSync(fileURLToPath(url)).isFile());
        for(const [url,w,h] of state.src){
          assert.ok(w===2560&&h===1440&&state.links.includes(url));
          const f=fileURLToPath(url);assert.equal(hash(f),receipt.images[path.basename(f)]);
        }
        return state;
      };
      await inspect();
      await page.screenshot({path:path.join(root,width+'.png'),fullPage:true});
      await page.selectOption("#api","vk");await page.selectOption("#seed","2617");
      await page.selectOption("#pose","move-119");await page.selectOption("#b","full");
      const state=await inspect();assert.equal(state.size,4);
      assert.ok(state.src[1][0].endsWith("vk-move-119-2617-full.png"));
      await page.click("#paired");
      const both=await inspect();assert.equal(both.size,2);
      assert.ok(both.src[1][0].endsWith("vk-hold-120-2617-full.png"));
      await page.selectOption("#pose","move-360");await page.selectOption("#b","off");
      assert.ok(await page.isDisabled("#seed"));await page.click("#swap");
      assert.ok((await inspect()).src[0][0].endsWith("vk-move-360-2603-off.png"));
      await page.click('#views button[value="0"]');await page.locator("#split").press("ArrowRight");
      assert.equal(await page.locator("#frame").evaluate(el=>el.style.getPropertyValue("--split")),"1%");
      assert.deepEqual(errors,[]);
      result.views.push({width,screenshot:hash(path.join(root,width+'.png'))});
      await page.close();
    }
    result.passed=true;
    console.log('Verified offline viewer, comparison, keyboard, mobile and desktop');
  }finally{await browser.close();fs.writeFileSync(path.join(root,'result.json'),JSON.stringify(result,null,2))}
})().catch(e=>{console.error(e);process.exitCode=1});
