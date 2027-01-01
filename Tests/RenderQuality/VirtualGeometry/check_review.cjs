// Local report smoke check. No server, sign-in, or external requests.
const fs = require('node:fs');
const path = require('node:path');
const { pathToFileURL } = require('node:url');
const assert = require('node:assert/strict');
const { createHash } = require('node:crypto');
const { chromium } = require(require.resolve('playwright', {
  paths: [process.cwd(), path.join(require('node:os').homedir(),
    '.cache/codex-runtimes/codex-primary-runtime/dependencies/node')]
}));
const doc = path.resolve('ArchitectureReview/VirtualGeometryGI.html');
const tag = process.argv[2];
if (tag && !/^[a-z][a-z0-9-]{0,45}$/.test(tag)) throw new Error('Use a fresh local tag');
const output = path.resolve('build/VG', tag || '');
if (tag) fs.mkdirSync(output);
(async () => {
  const browser = await chromium.launch({ channel: 'chrome', headless: true, args: ['--disable-gpu'] });
  const results = [];
  try {
    for (const width of [1440, 390]) {
      const page = await browser.newPage({ viewport: { width, height: 960 } });
      const errors = [];
      page.on('pageerror', error => errors.push(error.message));
      await page.route(/^https?:/, route => { errors.push(route.request().url()); return route.abort(); });
      await page.goto(pathToFileURL(doc).href);
      await page.waitForSelector('#chart polyline', {timeout: 4000});
      await page.evaluate(() => Promise.all([...document.images].map(img => img.decode())));
      await page.screenshot({path: path.join(output, 'review-'+width+'.png'), fullPage: true, animations:'disabled'});
      await page.screenshot({path: path.join(output, 'first-'+width+'.png'), animations:'disabled'});
      for (const id of ['reflections','tour','cache','walk','pressure','zones','mapping','resolve','proxy','budget','trajectory','support']) {
        await page.locator('#'+id).screenshot({path:path.join(output, id+'-'+width+'.png'), animations:'disabled'});
      }
      assert.equal(await page.locator('#miss').innerText(), '652');
      await page.locator('#policy').selectOption('announced-cut');
      assert.equal(await page.locator('#miss').innerText(), '0');
      await page.locator('#jump [data-id="332"]').click();
      assert.equal(await page.locator('#miss').innerText(), '427');
      await page.locator('#tick').press('Home');
      assert.equal(await page.locator('#tick').inputValue(), '1');
      await page.locator('#divider').press('ArrowRight');
      assert.equal(await page.locator('#divider').inputValue(), '45');
      for (const group of ['modes','cameras','api','settle','signal','timingBackend','gorgeViews','rayBackend']) {
        for (const button of await page.locator('#'+group+' button').all()) {
          await button.click();
          assert.equal(await button.getAttribute('aria-pressed'), 'true');
          await page.evaluate(() => Promise.all([...document.images].map(img => img.decode())));
        }
      }
      assert.equal(await page.locator('#perfbody tr').count(), 4);
      assert.equal(await page.locator('#geometryTime tr').count(), 4);
      assert.equal(await page.locator('#gorgeSaved').innerText(), '0');
      await page.locator('#gorgeViews [data-id="forest"]').click();
      assert.equal(await page.locator('#gorgeSaved').innerText(), '371,968');
      for (const [view, expected] of [['early',['229,888','229,888','287,232']],
                                      ['late',['275,328','119,168','119,168']],
                                      ['fault',['275,328','0','0']]]) {
        await page.locator('#walkWindows [data-id="'+view+'"]').click();
        for (const [step, count] of expected.entries()) {
          await page.locator('#walkSteps [data-id="'+step+'"]').click();
          await page.locator('#walkPhoto').evaluate(img => img.decode());
          assert.equal(await page.locator('#walkSaved').innerText(), count);
          assert.equal(await page.locator('#walkState').innerText(), count === '0' ? '回退' : '就绪');
          assert.equal(await page.locator('#walkRows tr.bright').count(), 1);
        }
      }
      assert.equal(await page.locator('#rayTable tr').count(), 3);
      assert.equal(await page.locator('#limitNumber').innerText(), '12 页');
      assert.equal(await page.locator('#logicalReads').innerText(), '58');
      await page.locator('#pageLimit').press('End');
      assert.equal(await page.locator('#logicalReads').innerText(), '2,170');
      assert.equal(await page.locator('#savedRatio').innerText(), '100.0%');
      await page.locator('#pageLimit').press('Home');
      assert.equal(await page.locator('#limitNumber').innerText(), '4 页');
      assert.equal(await page.locator('#pageRows tr').count(), 2);
      assert.equal(await page.locator('#edgeTiming tr').count(), 6);
      assert.match(await page.locator('#tileCoverage').innerText(), /1,022/);
      assert.match(await page.locator('#edgeSeeds').innerText(), /^[0-4] \/ 4$/);
      assert.equal(await page.locator('#pairedRows tr').count(), 4);
      for (const api of ['dx12','vulkan']) {
        await page.locator('#cacheApi [data-id="'+api+'"]').click();
        for (const phase of ['moved','sweep','settle']) {
          await page.locator('#cachePhase [data-id="'+phase+'"]').click();
          await page.evaluate(() => Promise.all([...document.images].map(img => img.decode())));
          const values = await page.locator('#cache figcaption b').allInnerTexts();
          const [a,b] = values.map(v => Number(v.split(' ')[1]));
          assert.ok(a > b && (phase === 'moved' ? b === 0 : b > 0));
          assert.equal(await page.locator('#cacheTimes tr').count(), 3);
        }
      }
      for (const backend of ['vulkan','dx12']) {
        await page.locator('#api [data-id="'+backend+'"]').click();
        for (const phase of ['jump','sweep','settle']) {
          await page.locator('#settle [data-id="'+phase+'"]').click();
          const [x, y] = await Promise.all(['#jointValue','#separateValue'].map(async id =>
            Number((await page.locator(id).innerText()).split(' ')[1])));
          assert.ok(x > y && y > 0);
          await page.evaluate(() => Promise.all([...document.images].map(img => img.decode())));
          assert.deepEqual(await page.locator('#pairedRows tr').first().locator('td').allTextContents()
            .then(a => a.slice(1,3).map(Number)), [x,y]);
        }
      }
      assert.equal(await page.locator('#motion tr').count(), 4);
      for (const api of ['dx12','vulkan']) {
        await page.locator('#tourApi [data-id="'+api+'"]').click();
        for (const tick of ['120','360']) {
          await page.locator('#tourTick [data-id="'+tick+'"]').click();
          await page.evaluate(()=>Promise.all(['tourOld','tourNew'].map(id=>document.getElementById(id).decode())));
          assert.equal(await page.locator('#tourMiss').innerText(),tick==='120'?'21':'28');
          assert.ok(parseFloat(await page.locator('#tourRate').innerText())>95);
          assert.equal(await page.locator('#tourData tr').count(),3);
        }
        await page.locator('#tourDivider').press('End');
        assert.equal(await page.locator('#tourStage').evaluate(x=>x.style.getPropertyValue('--split')),'100%');
        await page.locator('#proxyApi [data-id="'+api+'"]').click();
        assert.equal(await page.locator('#proxyBars .meter').count(),3);
        assert.equal(await page.locator('#proxyBlas').innerText(),'2 → 3');
        assert.equal(await page.locator('#proxyDraws').innerText(),'24 → 33');
        assert.match(await page.locator('#proxyCases').innerText(),/6 个运动附件/);
        await page.locator('#mapApi [data-id="'+api+'"]').click();
        await page.locator('#visBackend [data-id="'+api+'"]').click();
        for(const view of ['hero','forest']){
          await page.locator('#visPose [data-id="'+view+'"]').click();
          assert.deepEqual((await page.locator('#visErrors tr').last().locator('td').allTextContents()).slice(1),
                           ['0','0','0','8 / 8']);
          assert.equal(await page.locator('#visCost tr').count(),2);
          assert.match(await page.locator('#visVerdict').innerText(),/240/);
          assert.match(await page.locator('#visClip').innerText(),view==='hero'?/2,509/:/374/);
        }
        await page.locator('#reflectionApi [data-id="'+api+'"]').click();
        for(const view of ['moved','jump','sweep','settle']){
          await page.locator('#reflectionMode [data-id="'+view+'"]').click();
          await page.evaluate(()=>Promise.all(['reflectionOn','reflectionOff'].map(id=>document.getElementById(id).decode())));
          assert.ok(Number(await page.locator('#reflectionMae').innerText())>0);
          assert.equal(await page.locator('#reflectionRows tr').count(),3);
        }
        await page.locator('#reflectionDivider').press('Home');
        await page.locator('#reflectionDivider').press('ArrowRight');
        assert.equal(await page.locator('#reflectionDivider').inputValue(),'1');
        assert.equal(await page.locator('#reflectionStage').evaluate(x=>x.style.getPropertyValue('--split')),'1%');
        await page.locator('#supportApi [data-id="'+api+'"]').click();
        for (const mode of ['both','moved','jump','sweep','settle']) {
          await page.locator('#supportStage [data-id="'+mode+'"]').click();
          const number=async id=>Number((await page.locator('#'+id).innerText()).replaceAll(',',''));
          const skipped=await number('supportSkip');
          assert.equal(skipped===0,['both','moved'].includes(mode));
          assert.ok((await number('supportActual'))>=skipped);
          assert.ok((await number('supportFrom'))>0 && (await number('supportTo'))>0);
          assert.equal(await page.locator('#supportTime tr').count(),2);
        }
        const slider = page.locator('#mapLimit');
        await slider.press('Home');
        const first = Number((await page.locator('#mapGood').innerText()).replaceAll(',',''));
        await slider.press('ArrowRight');
        await slider.press('ArrowRight');
        assert.equal(await page.locator('#mapGood').innerText(),'903');
        assert.equal(await page.locator('#mapBad').innerText(),'238');
        await slider.press('End');
        assert.ok(first<903 && Number((await page.locator('#mapGood').innerText()).replaceAll(',',''))>903);
        await page.locator('#zoneApi [data-id="'+api+'"]').click();
        await page.locator('#zonePolicy [data-id="retain"]').click();
        const zone = page.locator('#zoneTick');
        for (const tick of ['1','61','81','101','150','210','255','305','331','420']) {
          await zone.selectOption(tick);
          const n = await page.locator('#zoneA rect').count();
          assert.ok(n > 0);
          assert.equal(await page.locator('#zoneB rect').count(),n);
          for (const id of ['zoneA','zoneB']) {
            const missing = await page.locator('#'+id+' rect[fill="#ffac6c"]').count();
            assert.equal(Number(await page.locator('#'+id+'Miss').innerText()), missing);
            assert.equal(Number(await page.locator('#'+id+'Hit').innerText()), n-missing);
          }
          if (['61','81','101'].includes(tick)) {
            assert.equal(await page.locator('#zoneBMiss').innerText(),'0');
            assert.equal(Number(await page.locator('#zoneAMiss').innerText()), n);
          }
        }
        await zone.selectOption('61');
        await page.locator('#zonePolicy [data-id="damaged"]').click();
        assert.equal(await page.locator('#zoneBMiss').innerText(),'1');
        assert.equal(await page.locator('#zoneRows tr').count(),3);
        await page.locator('#pathApi [data-id="'+api+'"]').click();
        for (const order of [0,1]) {
          await page.locator('#pathOrder [data-id="'+order+'"]').click();
          await page.locator('#pathSignal [data-id="rays"]').click();
          await page.locator('#lightJump [data-id="120"]').click();
          assert.equal(await page.locator('#motionChart polyline').count(), 2);
          assert.equal(await page.locator('#pathFrame').innerText(), '120');
          const value = async id=>parseFloat(await page.locator('#'+id).innerText());
          assert.ok(await value('pathSplit') < await value('pathCoupled'));
          assert.notEqual(await page.locator('#pathShort').innerText(), '0');
          await page.locator('#lightJump [data-id="160"]').click();
          assert.notEqual(await page.locator('#pathShort').innerText(), '0');
          await page.locator('#lightJump [data-id="220"]').click();
          assert.equal(await page.locator('#pathShort').innerText(), '0');
          await page.locator('#pathSignal [data-id="gpu"]').click();
          await page.locator('#lightTick').press('Home');
          assert.equal(await page.locator('#pathFrame').innerText(), '61');
        }
      }
      assert.equal(await page.locator('#lod tr').count(), 3);
      assert.ok(await page.evaluate(() => document.documentElement.scrollWidth <= window.innerWidth));
      const clipped = await page.evaluate(() => Array.from(document.querySelectorAll('.table'))
        .filter(el => el.scrollWidth > el.clientWidth+1)
        .map(el => el.querySelector('tbody')?.id || el.textContent.slice(0,35)));
      assert.deepEqual(clipped, []);
      assert.deepEqual(errors, []);
      results.push({width, errors});
      await page.close();
    }
  } finally {
    await browser.close();
  }
  const sha256 = createHash('sha256').update(fs.readFileSync(doc)).digest('hex');
  fs.writeFileSync(path.join(output, 'review-check.json'), JSON.stringify({sha256, results}, null, 2));
})().catch(error => {console.error(error); process.exitCode = 1;});
