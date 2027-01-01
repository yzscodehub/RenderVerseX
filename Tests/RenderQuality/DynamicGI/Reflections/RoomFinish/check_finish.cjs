// Headless local-only regression for the lighting comparison and image links.
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL, fileURLToPath} = require('node:url');
const assert = require('node:assert/strict');
const {createHash} = require('node:crypto');
const {chromium} = require(require.resolve('playwright', {paths: [process.cwd(),
  path.join(require('node:os').homedir(),'.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));
const tag = process.argv[2];
assert.ok(tag && /^[a-z][a-z0-9-]{0,40}$/.test(tag));
const dir = path.resolve('build/G3',tag);
const entry = path.resolve('ArchitectureReview/RoomFinish.html');
const sha256 = file => createHash('sha256').update(fs.readFileSync(file)).digest('hex');
fs.mkdirSync(dir);
(async()=>{
  const browser = await chromium.launch({channel:'chrome', headless:true, args:['--disable-gpu']});
  const views = [];
  try {
    for (const width of [1440, 390, 320]) {
      const page = await browser.newPage({viewport:{width,height:1000}});
      const errors = [];
      page.on('pageerror',e=>errors.push(e.message));
      await page.route(/^https?:/, r=>{errors.push(r.request().url());return r.abort()});
      await page.goto(pathToFileURL(entry).href);
      const ready = () => page.evaluate(()=>Promise.all([...document.images].map(img=>img.decode())));
      await ready();
      const capture = async name=>{
        const file = path.join(dir,name+'-'+width+'.png');
        await page.screenshot({path:file,fullPage:true});
        return sha256(file);
      };
      const first = await capture('room');
      let count = 0;
      for(const api of ['dx12','vulkan']){
        await page.locator('#api [value="'+api+'"]').click();
        for (const key of ['120','360','hero','ray']) {
          await page.locator('#views [value="'+key+'"]').click();
          await ready();
          const result=await page.evaluate(()=>({
            width:document.documentElement.scrollWidth, distinct:document.images[0].src!==document.images[1].src,
            count:[...document.images].filter(i=>i.complete&&i.naturalWidth===1440&&i.naturalHeight===810).length,
            image:document.getElementById('fullSize').href
          }));
          assert.equal(result.width,width);
          assert.equal(result.distinct,true);
          assert.equal(result.count,2);
          const image = fileURLToPath(result.image);
          const imageName = api+'-'+(key==='ray'?'hero':key)+'.png';
          assert.equal(path.basename(image),imageName);
          const record = JSON.parse(fs.readFileSync(path.join(path.dirname(image),'inventory.json'),'utf8'));
          assert.equal(sha256(image),record.images[imageName].sha256);
          assert.equal(sha256(record.images[imageName].source),record.images[imageName].original);
          for(const prop of ['1','2','3'])assert.match(await page.locator('#measure'+prop).innerText(),/\d+\.\d\s*→\s*\d+\.\d/);
          ++count;
        }
      }
      const slider=page.locator('#divider');
      for(const [id,n] of [['onlyLeft',100],['onlyRight',0],['split',50]]) {
        await page.locator('#'+id).click();
        assert.equal(await slider.inputValue(),String(n));
      }
      await slider.press('ArrowRight');
      assert.equal(await page.locator('#stage').evaluate(el=>el.style.getPropertyValue('--split')), '51%');
      const reference=await capture('reference');
      await page.locator('summary').click();
      assert.equal(await page.evaluate(()=>document.documentElement.scrollWidth),width);
      assert.deepEqual(errors,[]);
      views.push({width,count,first,reference,errors});
      await page.close();
    }
  } finally {
    await browser.close();
  }
  fs.writeFileSync(path.join(dir,'result.json'),JSON.stringify({sha256:sha256(entry),views},null,2));
})().catch(error=>{console.error(error);process.exitCode=1});
