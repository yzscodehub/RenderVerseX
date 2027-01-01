// Offline regression only. The engine and its build do not depend on Playwright.
const {chromium} = require('playwright');
const assert = require('node:assert/strict');
const path = require('node:path');
const fs = require('node:fs');
const {pathToFileURL} = require('node:url');
const {createHash} = require('node:crypto');
const source = path.resolve('ArchitectureReview/RenderingTransport.html');
const out = path.resolve(process.argv[2]);
const variants = ['materials','pattern','near','repair'];
async function check(browser, factor, width, height) {
    const page = await browser.newPage({viewport: {width,height}, deviceScaleFactor:1, offline:true});
    page.setDefaultTimeout(8000);
    const errors=[];
    page.on('pageerror', e=>errors.push(e.message));
    await page.route('**/*',r=>r.request().url().startsWith('file:')? r.continue(): r.abort());
    await page.goto(pathToFileURL(source).href);
    await page.evaluate(()=>Promise.all([...document.querySelectorAll('#right,#left')].map(e=>e.decode())));
    const result={width,height,states:[]};
    for(const group of variants) {
        await page.locator('[data-id='+group+']').click();
        for(const api of ['dx12','vulkan']) {
            const option=page.locator('[data-api='+api+']');
            if(await option.isEnabled())await option.click();
            await page.evaluate(()=>Promise.all([...document.querySelectorAll('#right,#left')].map(e=>e.decode())));
            const status=await page.evaluate(()=>({label:document.querySelector('#a').textContent,other:document.querySelector('#b').textContent,
                dimensions:['#left','#right'].map(s=>[document.querySelector(s).naturalWidth,document.querySelector(s).naturalHeight]),
                pageWidth:document.documentElement.scrollWidth, panelWidth:document.querySelector('#stage').getBoundingClientRect().width}));
            assert.deepEqual(status.dimensions, [[2560,1440],[2560,1440]]);
            assert(status.panelWidth>200);
            assert(status.pageWidth<=width+2,JSON.stringify(status));
            await page.locator('#range').focus();
            await page.keyboard.press('Home');
            assert.equal(await page.locator('#range').inputValue(),'0');
            await page.keyboard.press('End');
            assert.equal(await page.locator('#range').inputValue(),'100');
            await page.locator('#middle').click();
            assert.equal(await page.locator('#range').inputValue(),'50');
            await page.locator('#locator button').last().click();
            result.states.push({group,api,...status});
            if(api==='vulkan'&&group==='repair') {
                await page.evaluate(()=>window.scrollTo(0,0));
                await page.screenshot({path:path.join(out,'comparison-'+factor+'.png')});
            }
        }
    }
    for(const side of ['A','B']){
        await page.locator('#view'+side).click();
        await page.locator('#viewer').waitFor({state:'visible'});
        await page.locator('#fit').click();
        await page.locator('#close').click();
        await page.locator('#viewer').waitFor({state:'hidden'});
    }
    assert.deepEqual(errors,[]);
    await page.close();
    return result;
}
(async()=>{
    fs.mkdirSync(out);
    const browser=await chromium.launch({channel:'chrome',headless:true,args:['--disable-gpu','--disable-background-networking','--disable-sync','--no-first-run','--host-resolver-rules=MAP * ~NOTFOUND']});
    try {
        const checked=[];
        for(const dims of [['desktop',1440,1000],['mobile',390,844]])
            checked.push(await check(browser,...dims));
        fs.writeFileSync(path.join(out,'result.json'),JSON.stringify({passed:true,sourceSha256:createHash('sha256').update(fs.readFileSync(source)).digest('hex'),checked},null,2));
        console.log('Local comparison verified', checked.map(x=>[x.width,x.states.length]));
    } finally {await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1});
