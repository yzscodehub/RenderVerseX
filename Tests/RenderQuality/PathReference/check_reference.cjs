// Run from the repository root. Preserve each local review in a fresh directory.
const assert = require('node:assert/strict');
const {createHash} = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const {fileURLToPath, pathToFileURL} = require('node:url');
const {chromium} = require(require.resolve('playwright', {paths:[process.cwd(),
  path.join(require('node:os').homedir(), '.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]}));

const tag = process.argv[2];
assert.match(tag, /^[a-z][a-z0-9-]{0,40}$/);
const dir = path.resolve('build/Reference', tag);
const entry = path.resolve('build/RoomReference.html');
const url = pathToFileURL(entry).href;
const hash = file => createHash('sha256').update(fs.readFileSync(file)).digest('hex');
const keys = ['ssr','cpu','ray','diffuse','glossy','glass','error'];
const result = {passed:false, sha256:hash(entry), views:[], images:{}};
fs.mkdirSync(dir);

async function inspect(browser, width) {
  const page = await browser.newPage({viewport:{width,height:1024}});
  const view = {width, screenshots:{}, regions:[], errors:[]};
  result.views.push(view);
  page.on('pageerror', e => view.errors.push(e.message));
  page.on('requestfailed', req => view.errors.push(req.url()));
  await page.route(/^https?:/, route => route.abort());
  await page.goto(url);
  const data = JSON.parse(await page.locator('#reference').textContent());
  const local = relative => new URL(relative, url).href;
  const assets = keys.map(key => local(data.images[key]));
  assert.equal(new Set(assets).size, keys.length);
  assert.ok(data.regions.length > 0);
  assert.equal(await page.locator('#region option').count(), data.regions.length);
  assert.equal(await page.locator('#divider').inputValue(), '50');
  const text = await page.locator('main').innerText();
  for(const term of ['Golden','Wig42','ErfanMo77','CC BY 3.0',data.spp+' spp','深度 '+data.depth])
    assert.ok(text.includes(term), term);
  const links = await page.locator('a').evaluateAll(all => all.map(a => a.href));
  for(const required of ['../Tests/RenderQuality/PathReference/run.py','../Docs/build-truth.md#render-evidence',data.evidence])
    assert.ok(links.includes(local(required)), required);
  for(const href of links) assert.ok(fs.statSync(fileURLToPath(href)).isFile(), href);
  const capture = async name => {
    const filename = name+'-'+width+'.png';
    const file = path.join(dir, filename);
    await page.screenshot({path:file, fullPage:true});
    view.screenshots[filename] = hash(file);
  };
  const verify = async (left, right) => {
    const state = await page.evaluate(async () => {
      await Promise.all(Array.from(document.images, image => image.decode()));
      const q = id => document.getElementById(id);
      return {
        width:document.documentElement.scrollWidth,
        failed:!q('failure').hidden,
        sides:['left','right'].map(side => ({
          key:q(side).value,
          name:q(side).selectedOptions[0].textContent,
          label:q(side+'Tag').textContent,
          caption:q(side+'Caption').textContent,
          href:q(side+'Png').href,
          images:['Image','Crop'].map(suffix => {
            const image = q(side+suffix);
            return [image.src,image.naturalWidth,image.naturalHeight];
          })
        }))
      };
    });
    assert.equal(state.width, width);
    assert.equal(state.failed, false);
    for(const [i,key] of [left,right].entries()) {
      const side = state.sides[i], href = local(data.images[key]);
      assert.equal(side.key, key);
      assert.equal(side.name, side.label);
      assert.equal(side.name, side.caption);
      assert.equal(side.href, href);
      for(const image of side.images) assert.deepEqual(image, [href,2560,1440]);
      if(!result.images[key]) result.images[key] = hash(fileURLToPath(href));
    }
  };
  await verify('ssr','cpu');
  await capture('room');
  await page.locator('#swap').press('Enter');
  await verify('cpu','ssr');
  await page.locator('#swap').click();
  for(const [i,key] of keys.entries()) {
    const other = keys[(i+1)%keys.length];
    await page.selectOption('#left', key);
    await page.selectOption('#right', other);
    await verify(key, other);
  }
  view.layers = keys.length;
  const slider = page.locator('#divider');
  const position = async n => {
    assert.equal(await slider.inputValue(), String(n));
    assert.equal(await page.locator('#stage').evaluate(el => el.style.getPropertyValue('--split')), n+'%');
    assert.equal(await page.locator('.rule').isVisible(), n>0 && n<100);
  };
  for(const n of [100,0,50]) {
    await page.locator('.modes [value="'+n+'"]').click();
    await position(n);
  }
  for(const [key,n] of [['ArrowRight',51],['ArrowLeft',50],['Home',0],['End',100]]) {
    await slider.press(key);
    await position(n);
  }
  await page.locator('.modes [value="50"]').click();
  await page.selectOption('#left','glossy');
  await page.selectOption('#right','cpu');
  await verify('glossy','cpu');
  for(const r of data.regions) {
    await page.selectOption('#region', r.id);
    const crop = await page.evaluate(() => {
      const q = id => document.getElementById(id);
      return {
        width:document.documentElement.scrollWidth,
        rect:q('rect').textContent,
        name:q('region').selectedOptions[0].textContent,
        metrics:['ssrY','rayY','cpuY','relativeSE'].map(key => q(key).textContent),
        boxes:['left','right'].map(side => {
          const image = q(side+'Crop');
          const bounds = image.getBoundingClientRect();
          const box = image.nextElementSibling.getBoundingClientRect();
          const frame = image.parentElement.getBoundingClientRect();
          if(box.width<=0 || box.height<=0 || box.left<frame.left-1 || box.right>frame.right+1 ||
             box.top<frame.top-1 || box.bottom>frame.bottom+1) throw Error('ROI outside local view');
          return [(box.left-bounds.left)*2560/bounds.width,(box.top-bounds.top)*1440/bounds.height,
                  box.width*2560/bounds.width,box.height*1440/bounds.height].map(Math.round);
        })
      };
    });
    assert.equal(crop.width, width);
    assert.equal(crop.name, r.name);
    assert.deepEqual(crop.metrics, [r.ssrY.toFixed(1),r.rayY.toFixed(1),r.cpuY.toFixed(1),
                                    (100*r.relativeSE).toFixed(2)+'%']);
    for(const box of crop.boxes) assert.deepEqual(box, r.rect);
    const hdr=await page.locator('#radiance tr').allTextContents();
    assert.equal(await page.locator('#energy').textContent(),r.name+' · 线性 HDR');
    const d=r.hdr.dx12,v=r.hdr.vulkan;
    assert.ok(d.available&&v.available&&d.matched===v.matched);
    assert.equal(hdr.length,3);
    for(const [i,[k,m]] of [['cpuY','gpuY'],['cpuFirstGlossyY','resolvedSelectedY'],['cpuFirstDiffuseY','remainingY']].entries())
      assert.ok(hdr[i].endsWith(d[k].toFixed(3)+d[m].toFixed(3)+v[m].toFixed(3)));
    view.regions.push(r.id);
    if(r.id === 'mirror' || (r === data.regions.at(-1) && !data.regions.some(item => item.id==='mirror')))
      await capture('detail');
  }
  assert.deepEqual(view.errors, []);
  await page.close();
}

(async () => {
  const browser = await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
  try {
    for(const width of [1440,390,320]) await inspect(browser,width);
    assert.equal(hash(entry), result.sha256);
    result.passed = true;
  } finally {
    await browser.close();
  }
})().catch(error => {
  result.passed = false;
  result.error = String(error);
  console.error(error);
  process.exitCode = 1;
}).finally(() => fs.writeFileSync(path.join(dir,'result.json'),JSON.stringify(result,null,2)));
