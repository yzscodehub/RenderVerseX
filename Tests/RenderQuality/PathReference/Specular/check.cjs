const fs=require("node:fs"),path=require("node:path"),assert=require("node:assert/strict");
const {pathToFileURL,fileURLToPath}=require("node:url");
const {createHash}=require("node:crypto");
const {chromium}=require(require.resolve("playwright",{paths:[process.cwd(),
  path.join(require("node:os").homedir(),".cache/codex-runtimes/codex-primary-runtime/dependencies/node")]}));
const tag=process.argv[2],hash=p=>createHash("sha256").update(fs.readFileSync(p)).digest("hex");
assert.match(tag,/^spec-[a-z0-9-]{1,31}$/);
const root=path.resolve("build/Reference",tag),receiptFile=path.resolve("build/Reference/spec-visuals/result.json");
const receipt=JSON.parse(fs.readFileSync(receiptFile,"utf8"));
const ledger = JSON.parse(fs.readFileSync("build/Verification/RenderEvidence.json","utf8"));
assert.equal(ledger.schema, "RVX.RenderEvidence");
assert.equal(ledger.schemaVersion, 1);
assert.ok(ledger.evidence.some(e=>e.verificationId==="spec-visuals"&&e.result==="passed"&&e.artifactSha256===hash(receiptFile)));
assert.ok(receipt.passed&&Object.keys(receipt.images).length===196);
fs.mkdirSync(root);
(async()=>{
 const browser=await chromium.launch({channel:"chrome",headless:true,args:["--disable-gpu"]});
 const result={passed:false,script:hash(__filename),source:hash(receiptFile),views:[]};
 try{
  for(const reset of [true,false]){
   const stem=reset?"RoomRecovery":"RoomSpecular",file=path.resolve("build",stem+".html");
   assert.equal(hash(file),receipt.pages[path.basename(file)]);
   for(const width of [1440,390,320]){
    const page=await browser.newPage({viewport:{width,height:width===1440?1000:860},deviceScaleFactor:1});
    const errors=[];
    page.on("pageerror",err=>errors.push(err.message));
    await page.route(/^https?:/,r=>{errors.push(r.request().url());return r.abort()});
    await page.goto(pathToFileURL(file).href);
    const state=async()=>{
     await page.waitForSelector('#compare[aria-busy="false"]');
     const view=await page.evaluate(async()=>{
      const q=id=>document.getElementById(id);
      await Promise.all([...document.images].map(img=>img.decode()));
      return {
       width:document.documentElement.scrollWidth,warning:q("warning").textContent,
       label:[q("a").value,q("b").value],
       ticks:Array.from(q("ticks").children,e=>e.innerText),
       images:Array.from(document.images,i=>[i.src,i.naturalWidth,i.naturalHeight]),
       links:Array.from(document.links,a=>a.href),rows:q("rows").children.length,
       split:q("divider").value,zoom:q("compare").style.getPropertyValue("--zoom"),
       text:q("rows").textContent
      };
     });
     assert.ok(view.width<=width,view.width+" wider than "+width);
     assert.equal(view.warning,"");assert.equal(view.rows,4);
     assert.doesNotMatch(view.text,/undefined|NaN/);
     assert.notEqual(view.label[0],view.label[1]);
     for(const link of view.links)assert.ok(fs.statSync(fileURLToPath(link)).isFile(),link);
     for(const [url,w,h] of view.images){
       const p=fileURLToPath(url);
       assert.ok(w===2560&&h===1440&&view.links.includes(url));
       assert.equal(hash(p),receipt.images[path.basename(p)]);
     }
     return view;
    };
    const start=await state();
    const screenshot=path.join(root,stem+width+".png");
    await page.screenshot({path:screenshot,fullPage:true});
    await page.focus("#divider");await page.keyboard.press("ArrowRight");
    assert.ok(Number((await state()).split)>50);
    await page.click("#center");assert.equal((await state()).split,"50");
    await page.click("#swap");assert.deepEqual((await state()).label,[...start.label].reverse());
    await page.click('[data-api="vk"]');await page.selectOption("#seed","2617");
    await page.selectOption("#focus","window");assert.ok(Number((await state()).zoom)>1);
    if(reset){
      await page.selectOption("#pose","object");
      assert.deepEqual((await state()).ticks,["118","120","134"]);
      await page.getByRole("button",{name:"134",exact:true}).click();
      await page.selectOption("#b","warm");
      const v=await state();
      assert.ok(v.images[0][0].includes("vk-object-134-2617-warm.png"));
      assert.ok(v.text.includes("—"));
    }else{
      await page.selectOption("#b","smooth");
      await page.getByRole("button",{name:"360",exact:true}).click();
      const v=await state();
      assert.ok(v.images.every(row=>row[0].includes("vk-move-360-2617")));
      assert.ok(!v.label.includes("smooth"));
      await page.selectOption("#pose","fixed");
      assert.deepEqual((await state()).ticks,["120"]);
      await page.selectOption("#b","smooth");await state();
    }
    assert.deepEqual(errors,[]);
    result.views.push({stem,width,screenshot:hash(screenshot),headings:start.label});
    await page.close();
   }
  }
  result.passed=true;
  console.log("Local images and metrics verified on both pages at 1440, 390 and 320 pixels.");
 }finally{await browser.close();fs.writeFileSync(path.join(root,"result.json"),JSON.stringify(result,null,2))}
})().catch(e=>{console.error(e);process.exitCode=1});
