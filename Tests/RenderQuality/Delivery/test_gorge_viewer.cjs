// Exercise the local HTML at both widths and compare it with the registered optical reports.
const assert = require('node:assert/strict');
const {createHash} = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {chromium} = require('playwright');

const source = path.resolve('ArchitectureReview/SceneSampling.html');
const output = path.resolve(process.argv[2]);
const root = path.resolve('build/RVXBatch01');
const assets = path.join(root,'sample05-viewer');
const index = path.join(assets,'manifest.json');
const hash = file => createHash('sha256').update(fs.readFileSync(file)).digest('hex');
const json = file => JSON.parse(fs.readFileSync(file,'utf8'));
const fileURL = file => pathToFileURL(file).href;
const manifest = json(index);
const apis = ['dx12','vulkan'];
const pairs = ['full-shared','alpha-both','full-alpha','shared-both'];
const ticks = [898,899,900];
const title = {full:'全密度 · 完整遮罩',alpha:'全密度 · 精简遮罩',shared:'共享 · 完整遮罩',both:'共享 · 精简遮罩'};
const verdict = ok => ok?'通过':'未通过';
const number = value => value.toLocaleString('zh-CN');

function verifyArchive() {
    assert.equal(manifest.schema,'RVX.GorgeViewer.v1');
    assert.equal(manifest.prefix,'sample05');
    assert.equal(Object.keys(manifest.reports).length,14);
    assert.equal(Object.keys(manifest.captures).length,36);
    const reports = {}, files = new Set([fileURL(source)]);
    for (const [file,pin] of Object.entries(manifest.reports)) assert.equal(hash(file),pin,file);
    for (const api of apis) {
        const file = 'build/RVXBatch01/sample05-optical-'+api+'.json';
        const report = reports[api] = json(file);
        assert.equal(hash(file),manifest.reports[file]);
        assert.equal(report.evidenceComplete,true);
        assert.equal(report.backend,api);
        assert.equal(report.comparisons.length,7);
        for (const [arm,run] of Object.entries(report.observations)) {
            assert.equal(run.run,report.selection[arm]);
            assert.deepEqual(run.frames.map(f=>f.tick),ticks);
            for (const frame of run.frames) {
                const id = [api,arm,frame.tick].join('-');
                const item = manifest.captures[id];
                assert.equal(item.run,run.run);
                assert.equal(item.imageSha256,frame.imageSha256.toLowerCase());
                assert.equal(item.studySha256,run.studySha256);
                assert.equal(item.ppm,'build/win_x64_release/RealScene/Captures/'+item.run+'/'+frame.image);
                assert.equal(hash(item.ppm),item.imageSha256);
                if (Object.hasOwn(title,arm)) {
                    assert.equal(item.png,id+'.png');
                    const image = path.join(assets,item.png);
                    assert.equal(hash(image),item.pngSha256);
                    files.add(fileURL(image));
                } else assert.equal(item.png,undefined);
            }
        }
    }
    assert.equal(files.size,25);
    return {reports,files};
}

async function check(browser,width,height,{reports,files}) {
    const page = await browser.newPage({viewport:{width,height},deviceScaleFactor:1,offline:true});
    page.setDefaultTimeout(10000);
    const errors = [],states = [],visited = new Set();
    page.on('pageerror',e=>errors.push(e.message));
    page.on('console',msg=>{if(msg.type()==='error')errors.push(msg.text());});
    await page.route('**/*',route=>{
        const url = route.request().url();
        if (files.has(url)) return route.continue();
        errors.push('Unexpected request '+url);
        return route.abort();
    });
    await page.goto(fileURL(source));
    const el = selector => page.locator(selector);
    const choose = (key,value) => el('[data-'+key+'="'+value+'"]').click();
    const metadata = await page.evaluate(()=>JSON.parse(document.getElementById('data').textContent));
    assert.equal(metadata.manifestSha256,hash(index));
    assert.deepEqual(metadata.captures,manifest.captures);
    assert.equal(await el('#manifest').evaluate(a=>a.href),fileURL(index));
    const read = () => page.evaluate(async ()=>{
        const $ = id => document.getElementById(id);
        const images = ['left','right','lensA','lensB'].map($);
        await Promise.all(images.map(img=>img.decode()));
        const rows = id => [...$(id).rows].map(row=>[...row.cells].slice(1).map(td=>td.textContent));
        const panel = $('stage').getBoundingClientRect();
        return {
            urls:images.map(img=>img.currentSrc),links:[$('a').href,$('b').href],
            dimensions:images.map(img=>[img.naturalWidth,img.naturalHeight]),
            labels:[$('a').textContent,$('b').textContent],
            widths:images.map(img=>img.getBoundingClientRect().width),
            offsets:images.map(img=>img.style.transform),
            panel:panel.width,scroll:document.documentElement.scrollWidth,error:!$('fault').hidden,
            verdict:$('verdict').textContent,overall:$('overall').textContent,tag:$('tag').textContent,
            ratio:$('rayChange').textContent,work:rows('work'),errors:rows('errors'),audit:rows('audit'),
            selected:[...document.querySelectorAll('[aria-pressed="true"]')].map(button=>button.textContent)
        };
    });
    for (const api of apis) {
        await choose('api',api);
        const report = reports[api];
        for (const pair of pairs) {
            await choose('pair',pair);
            const arms = pair.split('-');
            const result = report.comparisons.find(p=>p.reference===arms[0]&&p.trial===arms[1]);
            for (const tick of ticks) {
                await choose('tick',tick);
                const status = await read();
                const i = tick-898;
                const test = result.frames[i];
                const frames = arms.map(arm=>report.observations[arm].frames[i]);
                const urls = arms.map(arm=>fileURL(path.join(assets,[api,arm,tick].join('-')+'.png')));
                assert.deepEqual(status.urls,[...urls,...urls]);
                assert.deepEqual(status.links,urls);
                assert.deepEqual(status.dimensions,Array(4).fill([2560,1440]));
                assert(status.labels.every((s,n)=>s.includes(title[arms[n]])));
                assert.equal(status.error,false);
                assert.equal(status.offsets[2],status.offsets[3]);
                assert.deepEqual(status.widths.slice(2),[10240,10240]);
                assert(status.widths.slice(0,2).every(w=>Math.abs(w-status.panel)<1));
                assert(status.scroll<=width+1 && status.panel>width*.55,JSON.stringify(status));
                assert.equal(status.overall,'后端全项'+verdict(report.passed));
                assert.equal(status.verdict,'本帧'+verdict(test.passed));
                assert(status.tag.includes(String(tick)) && status.tag.includes('本组三帧'+verdict(result.passed)));
                const percent = (test.rayFraction-1)*100;
                assert.equal(status.ratio,(percent>0?'+':'')+percent.toFixed(2)+'%');
                assert.deepEqual(status.work[0],frames.map(f=>number(f.diffuseGI.rays)));
                assert.deepEqual(status.work[4],frames.map(f=>number(f.sceneGI.sampling.sharedReceivers)));
                assert.deepEqual(status.work[6],frames.map(f=>number(f.sceneGI.sampling.fastMaskCandidates)));
                assert.equal(status.errors[0][0],number(test.error?.differentPixels??test.differentPixels));
                if (test.error) {
                    assert.equal(status.errors[1][0],test.error.values.mae.toFixed(4));
                    assert.equal(status.errors[3][0],test.error.values.p95+' / '+test.error.values.p99);
                    assert.equal(status.errors[7][0],test.temporal?
                        test.temporal.meanAbsRGB.toFixed(4)+' / '+test.temporal.p99:'—');
                }
                const controls = ['compare','compare-shared'];
                assert.deepEqual(status.audit[0],controls.map(arm=>number(
                    report.observations[arm].frames[i].sceneGI.sampling.fastMaskCandidates)));
                assert.deepEqual(status.audit[3],controls.map(arm=>verdict(
                    report.comparisons.find(p=>p.trial===arm&&p.sameDensity).frames[i].passed)));
                for (const url of urls)visited.add(url);
                states.push({api,pair,tick,panel:status.panel,ratio:status.ratio,verdict:status.verdict});
            }
        }
    }
    assert.equal(visited.size,24);
    await choose('pair','full-shared');
    const stage = el('#stage');
    await stage.scrollIntoViewIfNeeded();
    const box = await stage.boundingBox();
    const old = await el('#coordinates').textContent();
    await page.mouse.move(box.x+box.width*.5,box.y+box.height*.5);
    await page.mouse.down();
    await page.mouse.move(box.x+box.width*.25,box.y+box.height*.35,{steps:5});
    await page.mouse.up();
    assert(Math.abs(Number(await el('#range').inputValue())-25)<=1);
    assert.notEqual(await el('#coordinates').textContent(),old);
    await el('#range').focus();
    for (const [key,value] of [['Home','0'],['End','100']]) {
        await page.keyboard.press(key);
        assert.equal(await el('#range').inputValue(),value);
        assert.equal(await el('#edge').isVisible(),false);
    }
    await el('#center').click();
    assert.equal(await el('#range').inputValue(),'50');
    await choose('zoom',1);
    const native = await read();
    assert.deepEqual(native.widths.slice(0,2),[2560,2560]);
    assert.equal(native.offsets[0],native.offsets[1]);
    const peak = metadata.apis.vulkan.pairs['full-shared'].frames[2].peak;
    if (peak) {
        await el('#peak').click();
        assert.equal(await el('#coordinates').textContent(),'('+peak.x+', '+peak.y+')');
    } else await choose('zoom',4);
    const enlarged = await read();
    assert.deepEqual(enlarged.widths.slice(0,2),[10240,10240]);
    await choose('tick',898);
    const switched = await read();
    assert.deepEqual(switched.offsets.slice(0,2),enlarged.offsets.slice(0,2));
    assert(switched.scroll<=width+1);
    await choose('zoom',0);
    await el('summary').click();
    assert((await el('#proof').innerText()).includes(hash(index)));
    assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1));
    assert.deepEqual(errors,[]);
    await page.close();
    return {width,height,images:visited.size,states};
}

(async()=>{
    assert(!fs.existsSync(output),'Viewer evidence directory already exists');
    const archive = verifyArchive();
    const browser = await chromium.launch({channel:'chrome',headless:true,args:[
        '--disable-gpu','--disable-background-networking','--disable-sync','--no-first-run',
        '--host-resolver-rules=MAP * ~NOTFOUND'
    ]});
    try {
        const checked = [];
        for (const [width,height] of [[1440,1000],[390,844]])checked.push(await check(browser,width,height,archive));
        const result = {passed:true,offline:true,browser:browser.version(),sourceSha256:hash(source),
            manifestSha256:hash(index),opticalPassed:Object.fromEntries(apis.map(api=>[api,archive.reports[api].passed])),
            checked};
        fs.mkdirSync(output);
        fs.writeFileSync(path.join(output,'report.json'),JSON.stringify(result,null,2)+'\n',{flag:'wx'});
        console.log('Verified offline sampling viewer',checked.map(x=>[x.width,x.images,x.states.length]));
    } finally {
        await browser.close();
    }
})().catch(e=>{console.error(e);process.exitCode=1;});
