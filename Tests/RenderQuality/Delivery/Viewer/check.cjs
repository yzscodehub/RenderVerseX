// Offline acceptance of the registered viewer against the source matrix.
const fs = require("node:fs");
const path = require("node:path");
const assert = require("node:assert/strict");
const {pathToFileURL, fileURLToPath} = require("node:url");
const {createHash} = require("node:crypto");
const {chromium} = require(require.resolve("playwright", {paths: [
  process.cwd(), path.join(require("node:os").homedir(), ".cache/codex-runtimes/codex-primary-runtime/dependencies/node")
]}));

const [source, tag] = process.argv.slice(2);
for (const name of [source, tag]) assert.match(name, /^delivery-[a-z0-9-]{1,36}$/);
assert.notEqual(source, tag);
const batch = "build/RVXBatch01", reportFile = batch + "/" + source + "/result.json";
const read = file => JSON.parse(fs.readFileSync(file,"utf8"));
const hash = file => createHash("sha256").update(fs.readFileSync(file)).digest("hex");
const feature = read("build/Verification/RenderEvidence.json");
assert.equal(feature.schema, "RVX.RenderEvidence");
assert.equal(feature.schemaVersion, 1);
function registered(id, file) {
  const entries = feature.evidence.filter(e => e.verificationId === id);
  assert.equal(entries.length, 1);
  const entry = entries[0], plan = feature.verification.find(v => v.id === id);
  assert.ok(plan.required && plan.expectedArtifact === file && entry.artifact === file);
  assert.ok(entry.result === "passed" && entry.exitCode === 0 && entry.command === plan.command);
  assert.equal(entry.artifactSha256.toLowerCase(), hash(file));
  return read(file);
}

const report = registered(source, reportFile);
const matrixFile = batch + "/matrix.json", matrix = registered("delivery-matrix", matrixFile);
assert.equal(report.schema, "RVX.DeliveryViewer.v1");
assert.equal(report.passed, true);
assert.equal(report.matrixSha256, hash(matrixFile));
assert.equal(report.publisherSha256, hash(path.join(__dirname, "publish.py")));
assert.equal(report.templateSha256, hash(path.join(__dirname, "view.html.in")));
assert.equal(report.auditSha256, hash(path.join(__dirname, "../matrix.py")));
const file = path.resolve("build/RenderingBaseline.html"), root = path.resolve(batch, tag);
assert.equal(report.pages[path.basename(file)], hash(file));
assert.equal(fs.realpathSync(path.resolve(batch)), path.resolve(batch));
assert.equal(Object.keys(report.images).length, 16);
assert.equal(matrix.captures.length, 16);
assert.equal(matrix.rounds.length, 64);
const url = p => pathToFileURL(path.resolve(p)).href;
const expected = new Map();
for (const item of matrix.captures) {
  const key = [item.scene, item.backend, item.profile].join("-");
  const name = key + ".png", png = path.resolve(batch, source, "images", name);
  assert.equal(hash(png), report.images[name]);
  assert.equal(hash(item.image), item.imageSha256.toLowerCase());
  assert.equal(path.resolve(report.sources[name].path), item.image);
  assert.equal(report.sources[name].sha256, item.imageSha256.toLowerCase());
  expected.set(key, [url(png), url(item.image)]);
}
assert.equal(expected.size, 16);
fs.mkdirSync(root);

async function inspect(browser, width) {
  const mobile = width < 500;
  const page = await browser.newPage({viewport:{width, height:mobile ? 860 : 1000},
    isMobile:mobile, hasTouch:mobile, deviceScaleFactor:1, offline:true});
  page.setDefaultTimeout(8000);
  const errors = [], seen = new Set();
  page.on("pageerror", err => errors.push(err.message));
  page.on("requestfailed", req => errors.push(req.url()));
  await page.route(/^https?:/, route => { errors.push(route.request().url()); return route.abort(); });
  await page.goto(url(file));
  const state = async () => {
    await page.waitForSelector('#compare[aria-busy="false"]');
    const view = await page.evaluate(async () => {
      const q = id => document.getElementById(id);
      await Promise.all([...document.images].map(i => i.decode()));
      return {
        width:document.documentElement.scrollWidth, scene:q("slug").textContent,
        warning:q("warning").textContent,
        split:q("divider").value, line:q("compare").style.getPropertyValue("--split"),
        role:q("role").textContent, summary:q("overall").textContent,
        controls:[q("a").value, q("b").value],
        sources:[["left","ap","ar"],["right","bp","br"]].map(([image,png,ppm]) =>
            [q(image).src,q(png).href,q(ppm).href]),
        sizes:[...document.images].map(i => [i.naturalWidth, i.naturalHeight]),
        links:[...document.links].map(link => link.href),
        rows:[...document.querySelectorAll("[data-run]")].map(tr => ({
          key:tr.dataset.run, values:[...tr.cells].slice(1).map(td => td.textContent),
          errors:[...tr.cells].map(td => td.classList.contains("bad"))
        }))
      };
    });
    assert.ok(view.width <= width, view.width + " wider than " + width);
    assert.equal(view.warning, "");
    assert.equal(view.line, view.split + "%");
    assert.equal(view.sizes.length, 6);
    for (const size of view.sizes) assert.deepEqual(size, [2560,1440]);
    for (const link of view.links) assert.ok(fs.statSync(fileURLToPath(link)).isFile(),link);
    for (const doc of ["Docs/build-truth.md#render-evidence", "Samples/RenderVerseSamples/REAL_SCENE_SHOWCASES.md"])
      assert.ok(view.links.includes(new URL("../" + doc, url(file)).href));
    for (const [i, mode] of view.controls.entries()) {
      const key = view.scene + "-" + mode;
      const [png, ppm] = expected.get(key);
      assert.deepEqual(view.sources[i], [png,png,ppm]);
      seen.add(key);
    }
    assert.ok(view.summary.includes((32 - matrix.budgetByBackend.dx12.budgetMisses.length) + " / 32"));
    return view;
  };
  const start = await state();
  const screenshot = path.join(root, "baseline-" + width + ".png");
  await page.screenshot({path:screenshot, fullPage:true});
  await page.focus("#divider");
  for (const [key, split] of [["ArrowRight","51"],["End","100"],["Home","0"]]) {
    await page.keyboard.press(key);
    assert.equal((await state()).split,split);
  }
  await page.click("#center");
  assert.equal((await state()).split,"50");
  const box = await page.locator("#divider").boundingBox();
  const y = box.y + box.height / 2;
  if (mobile) {
    await page.touchscreen.tap(box.x + box.width * .75, y);
  } else {
    await page.mouse.move(box.x + box.width / 2, y);
    await page.mouse.down();
    await page.mouse.move(box.x + box.width * .75, y, {steps:5});
    await page.mouse.up();
  }
  assert.ok(Math.abs(Number((await state()).split) - 75) < 4);
  await page.click("#swap");
  assert.deepEqual((await state()).controls, [...start.controls].reverse());
  const scenes = page.locator("#film button");
  assert.equal(await scenes.count(), 4);
  let rounds = 0;
  for (let i = 0; i < 4; i++) {
    await scenes.nth(i).press("Enter");
    for (const [a,b] of [["dx12-realtime","vulkan-cinematic"],["vulkan-realtime","dx12-cinematic"]]) {
      await page.selectOption("#a",a);
      await page.selectOption("#b",b);
      assert.deepEqual((await state()).controls,[a,b]);
    }
    for (const api of ["dx12","vulkan"]) {
      await page.click('[data-api="' + api + '"]');
      const v = await state(), hard = api === "dx12";
      assert.ok(v.role.includes(hard ? "硬门槛" : "仅供参考"));
      const runs = matrix.rounds.filter(row => row.backend === api && row.scene === v.scene)
        .sort((a,b) => a.motion - b.motion || a.pair - b.pair);
      assert.equal(runs.length, 8);
      assert.deepEqual(v.rows, runs.map(run => {
        const t = run.timings, p = t.presentReturnIntervalMs;
        return {
          key:(run.motion ? "motion-" : "static-") + run.pair,
          values:[t.meanFps,p.mean,p.p95,p.p99,p.max].map(n => n.toFixed(2)).concat(String(t.overBudgetFrames)),
          errors:[false,hard && !t.meetsMeanFps,false,hard && !t.meetsP95,false,false,false]
        };
      }));
      rounds += runs.length;
    }
  }
  assert.equal(seen.size, 16);
  assert.deepEqual(errors, []);
  await page.close();
  return {width, screenshot:hash(screenshot), images:seen.size, rounds};
}

(async () => {
  const result = {schema:"RVX.DeliveryViewerBrowser.v1", passed:false, script:hash(__filename),
    source:hash(reportFile), page:hash(file), views:[]};
  let browser;
  try {
    browser = await chromium.launch({channel:"chrome", headless:true, args:["--disable-gpu"]});
    for (const width of [1440,390,320]) result.views.push(await inspect(browser,width));
    result.passed = true;
    console.log("Offline viewer verified at 1440, 390 and 320 px. 16 images and 64 timing rows per viewport.");
  } finally {
    if (browser) await browser.close();
    fs.writeFileSync(path.join(root,"result.json"), JSON.stringify(result,null,2) + "\n", {flag:"wx"});
  }
})().catch(err => {console.error(err); process.exitCode = 1;});
