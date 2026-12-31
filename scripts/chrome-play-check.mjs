#!/usr/bin/env node
/*
 * chrome-play-check.mjs - reproducible Chrome VA-API playback diagnostic
 * (P0-A / A3).  Launches scripts/chrome-tva.sh, loads a <video> page via CDP,
 * samples playback + driver counters and writes a summary + screenshot.
 *
 * Usage:
 *   node scripts/chrome-play-check.mjs --video /tmp/v.mp4 [--seconds 20]
 *        [--gl] [--out /tmp/chrome-diag] [--label 720p]
 *
 *   --gl    force the default GL compositing path (wrapper adds no Vulkan
 *           flags); without it the wrapper's Vulkan path is used.
 *   --out   output prefix (default /tmp/chrome-diag)
 *
 * Writes <out>.log (chrome stderr incl. driver trace), <out>.png
 * (screenshot) and prints a one-line JSON verdict.  Judgement is by driver
 * counters (stored frame / ExportSurfaceHandle), never by video.currentTime
 * alone - software fallback also advances currentTime.
 */
import { spawn } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';

function arg(name, def) {
  const i = process.argv.indexOf('--' + name);
  return i >= 0 && i + 1 < process.argv.length ? process.argv[i + 1] : def;
}
const has = name => process.argv.includes('--' + name);

const video = arg('video', '/tmp/tva_test_h264.mp4');
if (!fs.existsSync(video)) { console.error('no such video:', video); process.exit(2); }
const seconds = parseInt(arg('seconds', '20'), 10);
const out = arg('out', '/tmp/chrome-diag');
const label = arg('label', path.basename(video));
const forceGL = has('gl');
const port = parseInt(arg('port', '9290'), 10);

const html = path.join('/tmp', `tva_play_${process.pid}.html`);
fs.writeFileSync(html, `<!doctype html><meta charset="utf-8">
<body style="margin:0;background:#000">
<video id="v" src="file://${video}" autoplay muted loop playsinline width="640"></video>
<pre id="s" style="color:#0f0;font:12px monospace"></pre>
<script>
const v = document.getElementById('v'), s = document.getElementById('s');
setInterval(() => { s.textContent = JSON.stringify({t: v.currentTime, rs: v.readyState,
  w: v.videoWidth, h: v.videoHeight, err: v.error && v.error.message}); }, 500);
</script>
`);

const repo = path.resolve(path.dirname(new URL(import.meta.url).pathname), '..');
const args = ['--no-sandbox', '--disable-dev-shm-usage',
  `--user-data-dir=/tmp/chrome-play-check-${process.pid}`,
  `--remote-debugging-port=${port}`,
  '--no-first-run', '--no-default-browser-check',
  '--window-size=660,460', '--window-position=0,0',
  '--autoplay-policy=no-user-gesture-required', '--allow-file-access-from-files',
  '--enable-logging=stderr', '--v=1', `file://${html}`];
if (forceGL) args.push('--use-gl=angle');   // blocks the wrapper's Vulkan default

const env = { ...process.env, TVA_VA_DEBUG: '1' };
const ch = spawn(path.join(repo, 'scripts', 'chrome-tva.sh'), args,
                 { env, stdio: ['ignore', 'ignore', 'pipe'] });
const logPath = out + '.log';
const log = fs.createWriteStream(logPath);
ch.stderr.on('data', d => log.write(d));
ch.on('exit', c => console.error(`[chrome exited rc=${c}]`));

const sleep = ms => new Promise(r => setTimeout(r, ms));
let list = null;
for (let i = 0; i < 100; i++) {
  try {
    list = await (await fetch(`http://127.0.0.1:${port}/json/list`)).json();
    if (list && list.some(t => t.type === 'page')) break;
  } catch {}
  await sleep(300);
}
if (!list || !list.some(t => t.type === 'page')) {
  console.log(JSON.stringify({ verdict: 'FAIL', reason: 'NO_CDP_TARGET', label }));
  ch.kill('SIGKILL'); process.exit(1);
}
const page = list.find(t => t.type === 'page');
const ws = new WebSocket(page.webSocketDebuggerUrl);
let id = 0; const pend = new Map();
ws.onmessage = ev => { const m = JSON.parse(ev.data);
  if (m.id && pend.has(m.id)) { pend.get(m.id)(m); pend.delete(m.id); } };
await new Promise((res, rej) => { ws.onopen = res; ws.onerror = rej; });
const call = (method, params) => new Promise(res => {
  const i = ++id; pend.set(i, res);
  ws.send(JSON.stringify({ id: i, method, params })); });

const samples = [];
const video_errors = [];
let dims_ok = false;
const t0 = Date.now();
while ((Date.now() - t0) / 1000 < seconds) {
  const r = await call('Runtime.evaluate', { expression:
    'document.getElementById("s").textContent', returnByValue: true });
  try {
    const st = JSON.parse(r?.result?.result?.value || '{}');
    if (st.err) video_errors.push(st.err);
    if (st.w && st.h) dims_ok = true;
    samples.push(st);
  } catch {}
  await sleep(2000);
}
const shot = await call('Page.captureScreenshot', { format: 'png' });
if (shot?.result?.data) fs.writeFileSync(out + '.png',
  Buffer.from(shot.result.data, 'base64'));

ws.close(); ch.kill('SIGTERM'); await sleep(1000); ch.kill('SIGKILL');
await sleep(500); log.end();

const logText = fs.existsSync(logPath) ? fs.readFileSync(logPath, 'utf8') : '';
const count = re => (logText.match(re) || []).length;
const summary = {
  label, path: video, mode: forceGL ? 'GL' : 'VULKAN', seconds,
  samples: samples.length,
  video: samples.at(-1) || null,
  stateChanges: samples.filter((s, i) => i && s.t !== samples[i - 1].t).length,
  storedFrames: count(/\[tva-va\] stored frame /g),
  exports: count(/ExportSurfaceHandle /g),
  renderPictures: count(/RenderPicture /g),
  decoderStatusErrors: count(/DecoderStatus::/g),
  videoErrors: video_errors.length,
  dimsOk: dims_ok,
  rebuildRefused: count(/REBUILD_REFUSED/g),
  fdOwnershipCrash: logText.includes('FD ownership violation'),
  gpuProcessExit: count(/GPU process exited/g),
  drmEnumFailure: count(/drmGetDevices2\(\) has not found/g),
  endPictureFail: count(/vaEndPicture failed/g),
  exportFail: count(/vaExportSurfaceHandle failed/g),
};
summary.verdict =
  summary.fdOwnershipCrash || summary.gpuProcessExit ? 'CRASH' :
  summary.storedFrames === 0 ? 'SOFTWARE_OR_NO_DECODE' :
  summary.exports === 0 ? 'NO_DMABUF_EXPORT' :
  summary.videoErrors.length > 0 || !summary.dimsOk ? 'MEDIA_ERROR' :
  summary.stateChanges > 0 && summary.storedFrames > 10
      ? 'PASS' : 'SUSPECT';
console.log(JSON.stringify(summary, null, 1));
console.log(`artifacts: ${logPath} ${out}.png`);
process.exit(summary.verdict === 'PASS' ? 0 : 1);
