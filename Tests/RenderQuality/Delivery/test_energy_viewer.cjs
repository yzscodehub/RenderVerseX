// The offline review must agree with every frame of the original report.
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {createHash} = require('node:crypto');
const {pathToFileURL} = require('node:url');
const {chromium} = require('playwright');

const source = path.resolve('build/SceneEnergy.html');
const url = pathToFileURL(source).href;
const output = path.resolve(process.argv[2]);
const raw = fs.readFileSync(source);
const digest = b => createHash('sha256').update(b).digest('hex');
const evidence = JSON.parse(raw.toString().match(/<script type="application\/json" id="evidence">(.+?)<\/script>/s)[1]);
const names = ['hero-room', 'hero-bistro'];

function verifyData() {
    const reports = {};
    const ledger = JSON.parse(fs.readFileSync('build/Verification/RenderEvidence.json'));
    assert.equal(ledger.schema, "RVX.RenderEvidence");
    assert.equal(ledger.schemaVersion, 1);
    for (const [key,pin] of Object.entries(evidence.pins)) {
        const receipt = ledger.evidence.find(r=>r.verificationId === key);
        const bytes = fs.readFileSync(path.resolve('build/RVXBatch01',key+'.json'));
        assert.equal(receipt.artifactSha256,pin);
        assert.equal(digest(bytes),pin);
        reports[key] = JSON.parse(bytes);
    }
    assert.equal(evidence.groups.length,8);
    assert.equal(new Set(evidence.groups.map(g=>g.prefix)).size,8);
    assert.equal(evidence.approval,false);
    assert.equal(Object.keys(reports).length,15);
    assert.deepEqual(evidence.limits,{mae:1,maxBias:.5,p95:4,p99:12,largeFraction:.001});
    let checked = 0;
    for (const group of evidence.groups) {
        const report=reports[group.prefix+'-energy-dx12'];
        assert.equal(evidence.host,report.executableSha256);
        assert.equal(group.archive,report.archiveSha256);
        for (const name of names) {
            const shot=report.shots[name], facts=group.shots[name];
            const measure=shot.linear.find(p=>p.before==='control-alpha' && p.after==='gather-alpha');
            const display=shot.display.find(p=>p.reference==='control-alpha' && p.trial==='gather-alpha');
            assert.equal(facts.run,shot.observations['gather-alpha'].run);
            assert.equal(facts.passed,shot.passed);
            assert.equal(facts.frames.length,3);
            facts.frames.forEach((frame,i)=>{
                assert.equal(frame.tick,118+i);
                assert.deepEqual(frame.rgb,display.frames[i].error.values);
                assert.deepEqual(frame.gates,display.frames[i].error.gates);
                assert.equal(frame.image,shot.observations['gather-alpha'].frames[i].imageSha256);
                assert.equal(frame.raw,shot.observations['control-alpha'].frames[i].linear.raw.plane);
                frame.data.forEach((d,s)=>{
                    const signal=measure.frames[i].planes[evidence.stages[s]];
                    assert.equal(d.net,signal.relativeSum);
                    assert.equal(d.absolute,signal.absoluteTileChange);
                    const bytes=Buffer.from(d.values,'base64');
                    assert.equal(bytes.length,14400);
                    assert.equal(digest(bytes),d.grid);
                    let sum=0;
                    for (let k=0;k<14400;k+=4) sum+=bytes.readFloatLE(k);
                    assert.ok(Math.abs(sum/3600-d.net)<2e-6);
                    ++checked;
                });
            });
        }
    }
    assert.equal(checked,240);
}

async function run(browser,width) {
    const page=await browser.newPage({viewport:{width,height:width>700?1130:930}, locale:'zh-CN'});
    const failures=[];
    page.on('pageerror',e=>failures.push(e.message));
    page.on('request',r=>{if(r.url()!==url) failures.push(r.url());});
    await page.route('**/*',r=>r.request().url()===url?r.continue():r.abort());
    await page.goto(url);
    await page.waitForSelector('#tableBody tr.selected',{timeout:8000});
    await page.screenshot({path:path.join(output,String(width)+'.png'),fullPage:true});
    const count=await page.evaluate(()=>{
        let cases=0;
        const get=id=>document.getElementById(id);
        const check=(ok,n)=>{if(!ok)throw Error(n+' at '+JSON.stringify(setting));};
        for(const scene of ['hero-room','hero-bistro']) {
            document.querySelector('#shots [data-key="'+scene+'"]').click();
            for(let i=0;i<8;i++) {
                get('tableBody').rows[i].querySelector('button').click();
                check(+get('variant').value===i,'select');
                for(let t=0;t<3;t++) {
                    document.querySelector('#ticks [data-key="'+t+'"]').click();
                    for(let s=0;s<5;s++) {
                        document.querySelector('#stage [data-key="'+s+'"]').click();
                        const frame=db.groups[i].shots[scene].frames[t], data=frame.data[s];
                        check(get('net1').textContent===pct(data.net),'net');
                        check(get('abs1').textContent===abs(data.absolute),'absolute');
                        check(get('tableBody').rows[i].cells[3].textContent===frame.rgb.mae.toFixed(3),'MAE');
                        check(get('rightTitle').textContent===db.groups[i].label,'method');
                        check(get('proof').textContent.includes(data.plane),'proof');
                        check(get('footer').textContent.includes('Tick '+frame.tick),'tick');
                        check(document.documentElement.scrollWidth<=innerWidth+1,'overflow');
                        check(get('left').clientWidth===get('right').clientWidth,'map extent');
                        check(surfaces[1].values.length===3600,'grid');
                        check(get('tableBody').querySelectorAll('tr.selected').length===1,'selected');
                        ++cases;
                    }
                }
            }
        }
        return cases;
    });
    assert.equal(count,240);
    await page.selectOption('#variant','5');
    assert.equal(await page.textContent('#rightTitle'),evidence.groups[5].label);
    await page.locator('#left').click({position:{x:2,y:2}});
    await page.keyboard.press('ArrowRight');
    assert.match(await page.textContent('#readout'),/\(1, 0\)/);
    await page.locator('summary').click();
    assert.ok(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth+1));
    assert.deepEqual(failures,[]);
    await page.close();
    return {width,count};
}

(async()=>{
    verifyData();
    fs.mkdirSync(output);
    const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu']});
    try{
        const views=[];
        for(const width of [1440,390,320]) views.push(await run(browser,width));
        fs.writeFileSync(path.join(output,'report.json'),JSON.stringify({passed:true,sha256:digest(raw),views},null,2),
                         {flag:'wx'});
        console.log('Verified 240 stage maps against original records, all selectors and three layouts.');
    }finally{await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1});
