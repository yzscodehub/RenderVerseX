// Offline replay of the production RGB8 and per-tile evidence.
const assert = require('node:assert/strict');
const {createHash} = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {gunzipSync} = require('node:zlib');
const {chromium} = require('playwright');

const html = path.resolve('ArchitectureReview/SceneAdaptive.html');
const initial = path.basename(process.argv[2]).startsWith('adapt56-viewer-');
const prefix = initial ? 'adapt56' : 'adapt56g';
const root = path.resolve('build/RVXBatch01',prefix+'-viewer');
const output = path.resolve(process.argv[2]);
const url = file => pathToFileURL(file).href;
const entry = url(html) + (initial ? '?trial=initial' : '');
const digest = bytes => createHash('sha256').update(bytes).digest('hex');
const read = file => fs.readFileSync(file);
const manifest = JSON.parse(read(path.join(root,'manifest.json')));
const modes = {full:'control-alpha',base:'gather-alpha',observe:'adaptive-observe',reuse:'adaptive-reuse'};

function validateArchive() {
    assert.equal(manifest.schema,'RVX.AdaptiveViewer.v1');
    assert.equal(manifest.prefix,prefix);
    assert.equal(manifest.visualApproval,false);
    assert.equal(manifest.performanceQualification,false);
    assert.equal(Object.keys(manifest.frames).length,30);
    const catalog=read(path.join(root,'catalog.js')).toString('utf8'), marker='window.RVX_ADAPTIVE=';
    assert(catalog.startsWith(marker)&&catalog.endsWith(';\n'));
    assert.deepEqual(JSON.parse(catalog.slice(marker.length,-2)),manifest);
    const allowed = new Set([entry,url(path.join(root,'catalog.js'))]);
    const reports = {};
    for (const api of ['dx12','vulkan']) {
        const meta=manifest.reports[api], bytes=read(meta.file);
        assert.equal(digest(bytes),meta.sha256);
        const rpt=reports[api]=JSON.parse(bytes);
        assert.equal(rpt.evidenceComplete,true);
        assert.equal(rpt.passed,meta.passed);
        assert.equal(rpt.product.archiveSha256,manifest.archiveSha256);
    }
    for (const [id,f] of Object.entries(manifest.frames)) {
        assert.equal(id,[f.api,f.shot,f.tick].join('-'));
        const shot=reports[f.api].shots[f.shot];
        const row=arm=>shot.observations[arm].frames.find(x=>x.tick===f.tick);
        const trial=row(modes.reuse);
        for(const [name,value] of Object.entries(f.geometry)){
            const info=trial.sceneGI.sampling;
            assert.equal(value,name==='fallback'?info.gather.fallbackReceivers:info.adaptive[name]);
        }
        assert.equal(Object.keys(f.geometry).length,10);
        for(const [arm,key] of Object.entries(modes))assert.equal(f.rays[arm],row(key).diffuseGI.rays);
        const failed=[];
        let matched=true;
        for(const pair of shot.comparisons){
            const checks=pair.frames.find(y=>y.tick===f.tick).checks;
            const keys=Object.keys(checks).filter(k=>!checks[k]);
            if(keys.length)failed.push({reference:pair.reference,trial:pair.trial,failed:keys});
            matched=matched&&checks.matchedInputs;
            if(pair.reference===modes.observe)matched=matched&&checks.planExact&&checks.decisionsExact&&checks.classCountsExact;
        }
        assert.equal(f.matched,matched);
        assert.deepEqual(f.issuePairs,failed);
        assert.deepEqual(f.issues,[...new Set(failed.flatMap(p=>p.failed))]);
        assert.equal(f.frameSequence,trial.frameSequence);
        assert.equal(f.passed,shot.comparisons.every(x=>x.frames.find(y=>y.tick===f.tick).passed));
        for(const arm of [...Object.keys(modes),'map']){
            const item=f.files[arm],name=item.key;
            assert.equal(name,id+'-'+arm);
            const file=path.join(root,name+'.js');
            allowed.add(url(file));
            const bundle=read(file);
            assert.equal(digest(bundle),item.jsSha256);
            const text=bundle.toString('ascii'),prefix='window.RVX_LOAD("'+name+'","';
            assert(text.startsWith(prefix)&&text.endsWith('");\n'));
            const bytes=gunzipSync(Buffer.from(text.slice(prefix.length,-4),'base64'));
            assert.equal(digest(bytes),item.sha256);
            assert.equal(bytes.length,item.bytes);
            const original=read(item.source);
            assert.equal(digest(original),item.sourceSha256);
            if(arm==='map'){
                assert.equal(bytes.length,57600*32);
                assert.equal(item.sha256,trial.adaptiveResult.map);
                assert.equal(item.sourceSha256,shot.observations[modes.reuse].logSha256.toLowerCase());
            }else{
                assert.equal(item.sourceSha256,row(modes[arm]).imageSha256.toLowerCase());
                assert.equal(bytes.length,2560*1440*3);
                assert(original.subarray(-bytes.length).equals(bytes));
            }
        }
    }
    assert.equal(allowed.size,152);
    return allowed;
}

async function inspect(browser, width, height, allowed) {
    const page=await browser.newPage({viewport:{width,height}});
    const errors=[];
    page.on('pageerror',err=>errors.push(String(err)));
    await page.route('**/*',route=>{
        if(!allowed.has(route.request().url())){
            errors.push('Unexpected resource '+route.request().url());
            return route.abort();
        }
        return route.continue();
    });
    const cases=[];
    const ready=async(id,ref)=>{
        await page.waitForFunction(key=>document.body.dataset.ready===key ||
            (!document.querySelector('#loading').hidden && !document.querySelector('#loading').textContent.startsWith('正在')),
            id+'-'+ref,{timeout:45000});
        const actual=await page.evaluate(()=>({
            loaded:document.body.dataset.ready,error:document.querySelector('#loading').innerText,
            overflow:document.documentElement.scrollWidth>window.innerWidth+1,
            saved:Number(document.querySelector('#saved').textContent.replaceAll(',','')),
            verdict:document.querySelector('#verdict').textContent,point:document.querySelector('#coord').textContent,
            displayed:document.querySelector('#kind').textContent,
            n:document.querySelector('#image').width, api:document.querySelector('#api [aria-pressed=true]').dataset.val
        }));
        assert.equal(actual.loaded,id+'-'+ref,actual.error);
        const record=manifest.frames[id];
        assert.equal(actual.overflow,false);
        assert.equal(actual.saved,record.geometry.sharedQuads*2);
        assert.equal(actual.api,record.api);
        assert.equal(actual.verdict.includes('配对存在差异'),!record.matched);
        assert.equal(actual.verdict.includes('通过')&&!actual.verdict.includes('未通过'),record.passed);
        if(actual.saved && ref==='base')assert(actual.displayed.includes('借用照度'));
        const rgb=await page.evaluate(()=>{
            const point=document.getElementById('coord').textContent.match(/\d+/g).map(Number);
            return {point,a:document.getElementById('rgbA').textContent,b:document.getElementById('rgbB').textContent};
        });
        const [x,y]=rgb.point;
        const pixel=k=>{
            const p=read(record.files[k].source).subarray(-2560*1440*3);
            const start=(x+y*2560)*3;
            return [...p.subarray(start,start+3)];
        };
        assert.deepEqual(rgb.a.split(/\s+/).map(Number),pixel(ref));
        assert.deepEqual(rgb.b.split(/\s+/).map(Number),pixel('reuse'));
        cases.push(actual);
    };
    await page.goto(entry);
    assert.equal(await page.inputValue('#trial'),initial ? 'initial' : 'guard');
    await ready('dx12-hero-gorge-120','base');
    for (const mode of ['groups','heat','split']){
        await page.click('#mode [data-val="'+mode+'"]');
        assert.equal(await page.locator('#mode [aria-pressed=true]').getAttribute('data-val'),mode);
    }
    await page.selectOption('#zoom','8');
    assert.equal(await page.locator('#image').evaluate(c=>c.width),320);
    await page.locator('#image').click();
    await page.keyboard.press('ArrowRight');
    await page.selectOption('#zoom','1');
    await page.click('#jump');
    await page.selectOption('#reference','observe');
    await ready('dx12-hero-gorge-120','observe');
    await page.selectOption('#reference','full');
    await ready('dx12-hero-gorge-120','full');
    await page.selectOption('#reference','base');
    await ready('dx12-hero-gorge-120','base');
    for(const shot of ['hero-room','hero-station','hero-gorge']){
        await page.selectOption('#shot',shot);
        await ready('dx12-'+shot+'-120','base');
    }
    await page.evaluate(()=>{
        const sel=document.getElementById('tick');
        for(const id of [118,119]) {
            sel.value=String(id);
            sel.dispatchEvent(new Event('change'));
        }
    });
    await ready('dx12-hero-gorge-119','base');
    await page.selectOption('#tick','120');
    await ready('dx12-hero-gorge-120','base');
    await page.click('#api [data-val="vulkan"]');
    await ready('vulkan-hero-gorge-120','base');
    for(const shot of ['hero-room','hero-station','hero-bistro','window']){
        await page.selectOption('#shot',shot);
        await ready('vulkan-'+shot+'-'+(shot==='window'?900:120),'base');
    }
    await page.selectOption('#tick','898');
    await ready('vulkan-window-898','base');
    await page.click('summary');
    assert((await page.locator('#proof').innerText()).includes(manifest.reports.vulkan.sha256));
    const pinned=manifest.frames['vulkan-window-898'].files.map;
    for(const hash of [pinned.sha256,pinned.sourceSha256])assert((await page.locator('#proof').innerText()).includes(hash));
    assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1));
    // Change only the in-memory test copy. While a new image loads and
    // after a checksum error no previous frame may retain a green verdict.
    const cleared = await page.evaluate(()=>{
        window.RVX_ADAPTIVE.frames['vulkan-window-899'].files.base.sha256='0'.repeat(64);
        const selector=document.getElementById('tick');
        selector.value='899';
        selector.dispatchEvent(new Event('change'));
        return !document.body.dataset.ready && !document.getElementById('verdict').textContent;
    });
    assert(cleared);
    await page.waitForFunction(()=>document.getElementById('loading').textContent.includes('摘要不符'));
    assert.equal(await page.locator('#verdict').textContent(),'');
    assert.equal(await page.locator('#proof').textContent(),'');
    assert(await page.locator('#jump').isDisabled());
    // Toggle archives without moving the pixel under inspection.
    const other = initial ? 'adapt56g' : 'adapt56';
    const second = path.resolve('build/RVXBatch01',other+'-viewer');
    const sibling = JSON.parse(read(path.join(second,'manifest.json')));
    assert.equal(sibling.prefix,other);
    const id='vulkan-window-898';
    const point = cases.at(-1).point;
    const [x,y] = point.match(/\d+/g);
    const params = new URLSearchParams({trial:initial?'guard':'initial',api:'vulkan',shot:'window',tick:898,
        reference:'base',mode:'groups',zoom:8,split:50,x,y});
    const next = url(html)+'?'+params;
    const roundTrip = new Set([next,url(path.join(second,'catalog.js'))]);
    for(const arm of ['base','reuse','map']){
        const v=sibling.frames[id].files[arm];
        const bundle=path.join(second,v.key+'.js');
        assert.equal(digest(read(bundle)),v.jsSha256);
        roundTrip.add(url(bundle));
    }
    await page.goto(entry);
    await ready('dx12-hero-gorge-120','base');
    await page.click('#api [data-val="vulkan"]');
    await ready('vulkan-hero-gorge-120','base');
    await page.selectOption('#shot','window');
    await ready('vulkan-window-900','base');
    await page.selectOption('#tick','898');
    await ready(id,'base');
    await page.click('#mode [data-val="groups"]');
    await page.selectOption('#zoom','8');
    await page.route('**/*',route=>roundTrip.has(route.request().url())?route.continue():route.fallback());
    await page.selectOption('#trial',initial?'guard':'initial');
    await page.waitForURL(next);
    await page.waitForFunction(expected=>document.body.dataset.ready==='vulkan-window-898-base' &&
        window.RVX_ADAPTIVE.prefix===expected,other);
    assert.equal(await page.locator('#coord').textContent(),point);
    assert.equal(await page.inputValue('#zoom'),'8');
    assert.equal(await page.locator('#mode [aria-pressed=true]').getAttribute('data-val'),'groups');
    assert((await page.locator('#proof').textContent()).includes(sibling.reports.vulkan.sha256));
    assert.deepEqual(errors,[]);
    await page.close();
    return {width,height,cases};
}

(async()=>{
    assert(!fs.existsSync(output));
    const allowed=validateArchive();
    const browser=await chromium.launch({channel:'chrome',headless:true,args:[
        '--disable-gpu','--disable-background-networking','--disable-sync','--no-first-run',
        '--host-resolver-rules=MAP * ~NOTFOUND'
    ]});
    try{
        const checks=[];
        for(const [w,h] of [[1440,1024],[390,844]])checks.push(await inspect(browser,w,h,allowed));
        const report={passed:true,offline:true,browser:browser.version(),html:digest(read(html)),
            manifest:digest(read(path.join(root,'manifest.json'))),files:150,checks};
        fs.mkdirSync(output);
        fs.writeFileSync(path.join(output,'report.json'),JSON.stringify(report,null,2)+'\n',{flag:'wx'});
        console.log('Verified 120 original RGB8 files and 30 masks at two widths.');
    }finally{await browser.close()}
})().catch(error=>{console.error(error);process.exitCode=1});
