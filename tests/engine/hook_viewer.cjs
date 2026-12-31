// Two browsers keep the display page out of the monitored session.
const assert = require('node:assert/strict');
const {spawn} = require('node:child_process');
const path = require('node:path');
const fs = require('node:fs');
const [core, runner, work, plugin, screenshot] = process.argv.slice(2);
const {chromium} = require(core);
const children = [];
const browsers = [];

function start(args, {viewer, playwright}) {
  const child = spawn(runner, args);
  children.push(child);
  return new Promise((resolve, reject) => {
    let output = '';
    child.on('error', reject);
    child.on('exit', () => reject(Error('browser exited before listening')));
    child.stderr.on('data', chunk => {
      output += chunk.toString();
      const socket = output.match(/Playwright listening on (ws:\/\/\S+)/)?.[1];
      const url = output.match(/Hook Viewer: (http:\/\/\S+)/)?.[1];
      if ((!playwright || socket) && (!viewer || url)) resolve({socket, url});
    });
  });
}

async function launch(profile, monitor) {
  const options = monitor ? ['--hook-ui=no-open', '--hook=' + plugin] : [];
  const connection = await start(['--no-sandbox', '--headless', '--playwright-port=0',
    '--user-data-dir=' + path.join(work, profile), ...options], {viewer:monitor, playwright:true});
  const browser = await chromium.connect(connection.socket, {timeout: 10000});
  browsers.push(browser);
  return {browser, url:connection.url};
}

async function test() {
  const source = await launch('monitor', true);
  const display = await launch('display', false);
  const page = await display.browser.newPage({viewport:{width:1280, height:800}});
  page.setDefaultTimeout(10000);
  const errors = [];
  page.on('pageerror', error => errors.push(error.name));
  await page.goto(source.url);
  const topic = name => page.waitForFunction(name =>
    document.querySelector('tbody').textContent.includes(name), name);
  await topic('session.start');
  assert(!page.url().includes('#'));
  const tab = await source.browser.newPage();
  await tab.goto('data:text/html,' + encodeURIComponent('<title>Test</title><iframe srcdoc="<p>subframe</p>"></iframe>'));
  await topic('subframe.created');
  await page.selectOption('#process', 'renderer');
  await page.fill('#search', 'subframe.created');
  const count = n => page.waitForFunction(n => document.getElementById('count').textContent === String(n), n);
  await count(1);
  await page.click('#pause');
  assert.equal(await page.textContent('#status'), 'Paused');
  await tab.reload();
  await page.waitForTimeout(700); // Longer than a poll. No delivery while paused.
  assert.equal(await page.textContent('#count'), '1');
  await page.click('#pause');
  await count(2);
  await page.click('#reset');
  await topic('monitor.attached');
  assert.deepEqual(errors, []);
  if (screenshot) await page.screenshot({path:screenshot});
  console.log('ok   live frames and plugin, private link, process and text filters, pause and resume');

  const file = path.join(work, 'replay.jsonl');
  const last = {ts_us:1, process:'browser', topic:'after.oversize'};
  fs.writeFileSync(file, 'x'.repeat(80000) + '\n' + JSON.stringify(last));
  const replay = await start(['--no-sandbox', '--headless', '--user-data-dir=' + path.join(work, 'replay'),
    '--hook-ui=no-open', '--hook-replay=' + file], {viewer:true});
  await page.goto(replay.url);
  await topic('log.oversize');
  await topic('after.oversize');
  await count(2);
  assert.match(await page.textContent('#summary'), /\b0 invalid\b/);
  assert.deepEqual(errors, []);
  console.log('ok   replay displays the oversize warning and the next record');
  console.log('2 of 2 checks passed');
}

const timer = setTimeout(() => {
  for (const child of children) child.kill();
  process.exit(2);
}, 45000);
test().catch(error => {
  console.error(error.name, error.message.replace(/#.*/g, '[private]'));
  process.exitCode = 1;
}).finally(async () => {
  for (const browser of browsers) await browser.close().catch(() => {});
  for (const child of children) child.kill();
  clearTimeout(timer);
});
