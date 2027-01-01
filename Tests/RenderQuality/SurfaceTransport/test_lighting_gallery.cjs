// Exercise the delivered file with local Chrome. No HTTP server or engine is involved.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {createHash} = require('node:crypto');
const {pathToFileURL} = require('node:url');
const {chromium} = require('playwright');

const source = path.resolve('ArchitectureReview/SceneLighting.html');
const out = path.resolve(process.argv[2]);
const root = path.resolve('build/RVXBatch01');
const assets = path.join(root, 'scene-light-gallery');
const manifestPath = path.join(assets, 'manifest.json');
const digest = file => createHash('sha256').update(fs.readFileSync(file)).digest('hex');
const load = file => JSON.parse(fs.readFileSync(file, 'utf8'));
const manifest = load(manifestPath);
const scenes = ['bistro-showcase', 'authored-living-room', 'roadside-station', 'rainfall-gorge'];
const apis = ['dx12', 'vulkan'];
const fileURL = file => pathToFileURL(file).href;

function input(name) {
    const file = path.join(root, name + '.json');
    assert.equal(manifest.reports['build/RVXBatch01/' + name + '.json'], digest(file));
    return load(file);
}

const outliers = input('scene-round-outliers');
const lightbox = input('scene-lightbox-comparison');
const northline = input('scene-north-lighting');

function verifyFiles() {
    assert.equal(manifest.schema, 'RVX.SceneLightingGallery.v1');
    assert.equal(Object.keys(manifest.captures).length, 54);
    assert.equal(outliers.inputSha256, digest(path.join(root,'scene-round-hero.json')));
    assert.equal(outliers.controlSha256, digest(path.join(root,'clip04-parity.json')));
    for (const [file, pin] of Object.entries(manifest.reports))
        assert.equal(digest(file), pin, file);
    for (const [name, capture] of Object.entries(manifest.captures)) {
        assert.equal(capture.png, name + '.png');
        assert.equal(digest(path.join(assets, capture.png)), capture.pngSha256, name);
    }
}

async function check(browser, width, height) {
    const page = await browser.newPage({viewport:{width,height}, deviceScaleFactor:1, offline:true});
    page.setDefaultTimeout(10000);
    const errors = [], states = [], visited = new Set();
    const allowed = new Set([fileURL(source), ...Object.values(manifest.captures)
        .map(row => fileURL(path.join(assets, row.png)))]);
    page.on('pageerror', e => errors.push(e.message));
    page.on('console', msg => { if (msg.type() === 'error') errors.push(msg.text()); });
    await page.route('**/*', route => {
        const url = route.request().url();
        if (allowed.has(url)) return route.continue();
        errors.push('Unexpected request ' + url);
        return route.abort();
    });
    await page.goto(fileURL(source));
    const element = selector => page.locator(selector);
    const click = selector => element(selector).click();
    const choose = (key,value) => click('[data-' + key + '="' + value + '"]');
    const select = (id,value) => element('#' + id).selectOption(value);
    assert.equal(await element('#manifest').getAttribute('href'), '../build/RVXBatch01/scene-light-gallery/manifest.json');
    assert.equal(await page.evaluate(() => JSON.parse(document.querySelector('#data').textContent).manifestSha256),
        digest(manifestPath));
    assert.deepEqual(await page.evaluate(() => JSON.parse(document.querySelector('#data').textContent).images),
        manifest.captures);

    async function pair(left, right, zoom = 0) {
        const status = await page.evaluate(async () => {
            const $ = id => document.getElementById(id);
            const images = [$('left'),$('right')];
            await Promise.all(images.map(img => img.decode()));
            const viewport = $('viewport').getBoundingClientRect();
            return {
                images:images.map(img => img.currentSrc),
                dimensions:images.map(img => [img.naturalWidth,img.naturalHeight]),
                widths:images.map(img => img.getBoundingClientRect().width),
                offsets:images.map(img => img.getBoundingClientRect().x - viewport.x),
                links:[$('a').href,$('b').href],
                labels:[$('a').textContent,$('b').textContent],
                panel:viewport.width, pageWidth:document.documentElement.scrollWidth,
                error:!$('error').hidden, heading:$('heading').textContent, profile:$('profile').textContent,
                metrics:[...$('metrics').querySelectorAll('b')].map(el => el.textContent),
                scope:$('scope').textContent
            };
        });
        const expected = [left,right].map(id => fileURL(path.join(assets, id + '.png')));
        assert.deepEqual(status.images, expected);
        assert.deepEqual(status.links, expected);
        assert.deepEqual(status.dimensions, [[2560,1440],[2560,1440]]);
        assert.equal(status.error, false);
        assert.equal(status.offsets[0], status.offsets[1]);
        assert(status.widths.every(w => Math.abs(w - (zoom ? 2560*zoom : status.panel)) < 1));
        assert(status.panel > width * .55 && status.pageWidth <= width + 1, JSON.stringify(status));
        visited.add(left);
        visited.add(right);
        states.push({left,right,zoom,heading:status.heading,labels:status.labels,panel:status.panel});
        return status;
    }

    for (const scene of scenes) {
        await choose('scene',scene);
        for (const [mode,profile] of [['lit','cinematic'],['diffuse','realtime']]) {
            await choose('mode',mode);
            const current = outliers.pairs.find(row => row.scene === scene && row.mode === mode);
            const prior = outliers.controls[scene + '/' + profile];
            for (const api of apis) {
                await select('axis',api);
                const status = await pair(prior.identity[api].runId, current.identity[api].runId);
                assert(status.labels[0].includes('历史') && status.labels[1].includes('本轮'));
                assert(status.profile.includes(mode) && status.profile.includes('clip04/current'));
            }
            const peak = current.over16.worstPoints[0];
            await element('#locate button').first().click();
            const expanded = await pair(current.identity.dx12.runId, current.identity.vulkan.runId,4);
            assert.equal(await element('#axis').inputValue(), 'round');
            assert.equal(expanded.heading, '本轮跨后端差异');
            assert.equal(expanded.metrics[1], String(peak.maxError));
            assert.equal(expanded.metrics[3], current.over64.pixels.toLocaleString('zh-CN'));
            assert((await element('#readout').innerText()).includes('(' + peak.x + ', ' + peak.y + ')'));
            const position = expanded.offsets[0] + (peak.x + .5) * 4;
            assert(position >= 0 && position < expanded.panel, 'Peak outside viewport');
            await select('axis','control');
            const control = await pair(prior.identity.dx12.runId,prior.identity.vulkan.runId);
            assert.equal(control.heading,'历史跨后端差异');
            assert.equal(control.metrics[1], String(prior.rgb8.peakAbsoluteChannelError));
        }
    }

    await choose('scene','box');
    for (const api of apis) {
        await choose('api',api);
        for (const mode of ['direct','diffuse','lit']) {
            await choose('mode',mode);
            const id = arm => ['scene-lightbox',arm,mode,api].join('-');
            await select('arms','dark');
            const box = await pair(id('dark'),id('red'));
            const mirror = lightbox.comparisons[api].observations.mirror[mode];
            assert.equal(box.metrics[0],mirror.redGain.toFixed(3));
            assert(box.profile.includes(mode) && box.profile.includes('视锥外'));
            await select('arms','blocked');
            const blocked = await pair(id('red'),id('blocked'));
            assert(blocked.labels[1].includes('遮挡'));
            if (mode === 'lit') {
                assert.equal(blocked.metrics[1],(mirror.suppression*100).toFixed(2)+'%');
                await element('#locate button').first().click();
                await pair(id('red'),id('blocked'),1);
            }
        }
    }

    await choose('scene','north');
    for (const api of apis) {
        await choose('api',api);
        const states = northline.observations[api].states;
        const ids = [360,480].map(tick => states[tick].run + '-roadside-station-deferred');
        const status = await pair(...ids);
        assert(status.labels[0].includes('关') && status.labels[1].includes('开'));
        assert.equal(status.metrics[0], '0 → 814 cd');
        assert.equal(status.metrics[1], '4 → 9');
        assert.equal(status.metrics[3], [360,480].map(tick => states[tick].meanY8.toFixed(2)).join(' → '));
        assert(status.scope.includes('未覆盖切换瞬间') && status.profile.includes('Northline'));
        await choose('scale',1);
        await pair(...ids,1);
        await choose('scale',0);
        await pair(...ids);
    }
    const viewport = element('#viewport');
    await viewport.scrollIntoViewIfNeeded();
    const rect = await viewport.boundingBox();
    await page.mouse.move(rect.x + rect.width/2,rect.y + rect.height/2);
    await page.mouse.down();
    await page.mouse.move(rect.x + rect.width/4,rect.y + rect.height/2,{steps:4});
    await page.mouse.up();
    assert(Math.abs(Number(await element('#range').inputValue())-25) <= 1);
    await element('#range').focus();
    for (const [key,value] of [['Home','0'],['End','100']]) {
        await page.keyboard.press(key);
        assert.equal(await element('#range').inputValue(),value);
        assert.equal(await element('#edge').isVisible(),false);
    }
    await click('#middle');
    assert.equal(await element('#range').inputValue(),'50');
    assert.equal(await element('#edge').isVisible(),true);
    await click('summary');
    assert((await element('#proof').innerText()).includes(digest(manifestPath)));
    assert(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth + 1));
    assert.deepEqual([...visited].sort(),Object.keys(manifest.captures).sort());
    assert.deepEqual(errors,[]);
    await page.close();
    return {width,height,images:visited.size,states};
}

(async () => {
    assert(!fs.existsSync(out),'Viewer evidence directory already exists');
    verifyFiles();
    const browser = await chromium.launch({channel:'chrome',headless:true,args:[
        '--disable-gpu','--disable-background-networking','--disable-sync','--no-first-run',
        '--host-resolver-rules=MAP * ~NOTFOUND'
    ]});
    try {
        const checked = [];
        for (const [width,height] of [[1440,1000],[390,844]]) checked.push(await check(browser,width,height));
        const report = {passed:true,sourceSha256:digest(source),manifestSha256:digest(manifestPath),
            browser:browser.version(),offline:true,checked};
        fs.mkdirSync(out);
        fs.writeFileSync(path.join(out,'report.json'),JSON.stringify(report,null,2)+'\n',{flag:'wx'});
        console.log('Verified offline lighting gallery',checked.map(x => [x.width,x.images,x.states.length]));
    } finally {
        await browser.close();
    }
})().catch(e => {console.error(e);process.exitCode=1;});
