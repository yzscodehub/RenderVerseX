// Exercise every independent run pair in the offline report, with network and GPU disabled.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {pathToFileURL} = require('node:url');
const {createHash} = require('node:crypto');
const {chromium} = require('playwright');

const source = path.resolve('ArchitectureReview/SceneRepeatability.html');
const output = path.resolve(process.argv[2]);
const entry = pathToFileURL(source).href;
const raw = fs.readFileSync(source);
const digest = b => createHash('sha256').update(b).digest('hex');
const db = JSON.parse(raw.toString().match(/<script type="application\/json" id="evidence">(.+?)<\/script>/s)[1]);
const dataFile = name => path.resolve('build/RVXBatch01', name);
const report = name => JSON.parse(fs.readFileSync(dataFile(name+'.json')));
const counts = s => {
    const buf = Buffer.from(s, 'base64');
    assert([0, 7200].includes(buf.length));
    let total = 0;
    for(let i=0; i<buf.length; i+=2){
        const n=buf.readUInt16LE(i);
        assert(n<=1024);
        total += n;
    }
    return total;
};

function checkData() {
    assert.equal(db.schema,'RVX.RepeatViewer.v1');
    assert.deepEqual(raw,fs.readFileSync(dataFile(db.prefix+'-viewer.html')));
    assert.equal(Object.keys(db.cases).length,11);
    const times=report(db.prefix+'-startup-proof');
    for(const [api,phases] of Object.entries(db.startup)){
        assert.equal(phases.length,3);
        phases.forEach(({median,rows},i)=>{
            const proof=times.backends[api][['before','serial','trial'][i]];
            assert.equal(median,proof.medianReadyMs);
            assert.equal(rows.length,3);
            rows.forEach((row,j)=>{
                assert.equal(row.ms,proof.runs[j].setupToReadyMs);
                assert.equal(row.revision,proof.runs[j].revision);
                assert.equal(row.spans.length,10);
                assert(row.spans.every(([,lane,start,ms,done])=>lane<2 && start+ms<=done+1e-6 && done<row.ms));
            });
        });
    }
    for(const [key,item] of Object.entries(db.cases)){
        const doc=report(item.label);
        const api=key.startsWith('station-dx12')?'dx12':'vulkan';
        const group=doc.backends ? doc.backends[api] : doc;
        assert.equal(group.comparisons.length,item.comparisons.length);
        for(const pair of item.comparisons){
            const proof=group.comparisons.find(x=>x.trial===pair.right);
            assert(proof);
            assert.equal(group.observations[0].run,pair.left);
            assert.equal(pair.frames.length,3);
            pair.frames.forEach((row,i)=>{
                const frame=proof.frames[i];
                assert.equal(frame.tick,row.tick);
                assert.equal(row.image.pixels,counts(row.image.bins));
                assert.equal(row.image.pixels===0,frame.checks.rgb8);
                assert.equal(row.failures.length===0,frame.passed && !(proof.inputDifferences||[]).length);
                if(frame.differentPixels!==undefined) assert.equal(row.image.pixels,frame.differentPixels);
                assert.equal(row.a.raw,group.observations[0].frames[i].adaptiveResult.raw);
                assert.equal(row.b.raw,group.observations.find(x=>x.run===pair.right).frames[i].adaptiveResult.raw);
            });
        }
    }
}

async function exercise(browser,width) {
    const page=await browser.newPage({viewport:{width,height:width>600?1250:850},locale:'zh-CN'});
    const errors=[];
    page.on('pageerror',e=>errors.push(e.message));
    page.on('request',r=>{if(r.url()!==entry)errors.push(r.url());});
    await page.route('**/*',r=>r.request().url()===entry?r.continue():r.abort());
    await page.goto(entry);
    await page.waitForSelector('#tracks .timing',{timeout:5000});
    const layout=async()=>assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1),
                                   'Horizontal overflow at '+width);
    await layout();
    await page.screenshot({path:path.join(output,'review-'+width+'.png'),fullPage:true});
    for(const api of ['dx12','vulkan']){
        await page.click('[data-api="'+api+'"]');
        for(let i=0;i<3;i++){
            await page.selectOption('#which',String(i));
            assert.equal(await page.locator('.bar').count(),30);
            assert.equal(await page.locator('.mark').count(),30);
            const shown=await page.locator('.num').allTextContents();
            assert.deepEqual(shown,db.startup[api].map(x=>x.rows[i].ms.toFixed(1)));
            await layout();
        }
    }
    let viewed=0;
    for(const [key,item] of Object.entries(db.cases)){
        const split=key.lastIndexOf('-');
        await page.selectOption('#view',key.slice(0,split));
        await page.selectOption('#version',key.slice(split+1));
        for(const [index,pair] of item.comparisons.entries()){
            await page.selectOption('#pair',String(index));
            for(const [i,frame] of pair.frames.entries()){
                await page.selectOption('#tick',String(i));
                const state=await page.evaluate(()=>({
                    ticks:document.querySelector('#tick').selectedOptions[0].label,
                    status:document.querySelector('#verdict').className,
                    count:document.querySelector('#pixels').textContent.replace(/,/g,''),
                    selected:document.querySelector('#runs').textContent,
                    rows:document.querySelectorAll('#values tr').length
                }));
                assert.equal(state.ticks,String(frame.tick));
                assert.equal(state.status,frame.failures.length?'fail':'same');
                assert.equal(+state.count,frame.image.pixels);
                assert.equal(state.selected,pair.left+'  /  '+pair.right);
                assert.equal(state.rows,8);
                await layout();
                viewed++;
            }
        }
    }
    assert.equal(viewed,72);
    await page.locator('#heat').hover();
    assert.match(await page.textContent('#cursor'),/左上角/);
    assert.deepEqual(errors,[]);
    await page.close();
    return {width,viewed,timelines:6};
}

(async()=>{
    checkData();
    fs.mkdirSync(output);
    const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
    try{
        const views=[];
        for(const width of [1440,390,320])views.push(await exercise(browser,width));
        fs.writeFileSync(path.join(output,'report.json'),JSON.stringify({passed:true,sha256:digest(raw),views},null,2),
                         {flag:'wx'});
        console.log('All 72 frame comparisons and six timelines checked per viewport.');
    }finally{await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1});
