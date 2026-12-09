// Relay helper for board_test.py: talks to the cloud relay like the web page.
// One JSON command per stdin line, one JSON answer per stdout line:
//   {"op":"send","file":f,"format":0|16,"label":n}       one photo (label 0-3) or video frame (255)
//   {"op":"video","file":f,"format":0|16,"count":n}     n video frames, as many in flight as allowed
//   {"op":"watch_start","n":k}  -> {"ids":[...]}         k website viewers of the board camera
//   {"op":"watch_stop","ids":[...]} -> per viewer: frames, fps, statuses, classes, seq gaps
//   {"op":"quit"}
// Run by board_test.py:  node relay.mjs <uploader web dir> <relay host>
import { createRequire } from 'node:module';
import { pathToFileURL } from 'node:url';
import { readFileSync, writeFileSync } from 'node:fs';
import { createInterface } from 'node:readline';

const [webdir, host] = process.argv.slice(2);
const WS = createRequire(webdir + '/package.json')('ws');
globalThis.location = new URL(`https://${host}/`);
globalThis.WebSocket = class extends WS {
  constructor(url, protocols) { super(url, protocols, { headers: { Origin: `https://${host}` } }); }
};
const { connectCloudCamera } = await import(pathToFileURL(webdir + '/src/cloudCamera.js'));

const out = obj => process.stdout.write(JSON.stringify(obj) + '\n');
const files = new Map();
const load = f => { if (!files.has(f)) files.set(f, new Uint8Array(readFileSync(f))); return files.get(f); };

let camera = null;              // { send, ac }
async function cam() {
  if (camera) return camera;
  const ac = new AbortController();
  const send = await connectCloudCamera('', ac.signal);
  camera = { send, ac };
  return camera;
}
function dropCamera() { if (camera) { camera.ac.abort(); camera = null; } }

const summary = r => ({
  ok: !!r.ok, classification: r.classification ?? null, error: r.error ?? null,
  lcdCount: r.videoDisplayed ?? null,
  fpgaMs: r.timing?.fpgaProcessingMs ?? null, cnnMs: r.timing?.fpgaClassificationMs ?? null,
  totalMs: r.timing?.totalMs ?? null,
});

async function sendOne(cmd) {
  const { send } = await cam();
  try { return summary(await send(load(cmd.file), cmd.format, cmd.label)); }
  catch (e) { dropCamera(); return { ok: false, error: String(e?.message ?? e), totalMs: e?.timing?.totalMs ?? null }; }
}

async function video(cmd) {
  const { send } = await cam();
  const frame = load(cmd.file);
  const limit = Math.max(1, Math.min(send.window, cmd.inflight ?? send.window));
  const results = [];
  let next = 0, inFlight = 0;
  const t0 = performance.now();
  try {
    await new Promise((resolve, reject) => {
      const pump = () => {
        while (inFlight < limit && next < cmd.count) {
          inFlight++; next++;
          send(frame, cmd.format, 255).then(r => {
            results.push(summary(r)); inFlight--;
            results.length === cmd.count ? resolve() : pump();
          }, reject);
        }
      };
      pump();
    });
  } catch (e) {
    dropCamera();
    return { ok: false, error: String(e?.message ?? e), done: results.length };
  }
  const secs = (performance.now() - t0) / 1000;
  const counts = results.map(r => r.lcdCount).filter(Number.isFinite);
  return {
    ok: results.every(r => r.ok), frames: results.length, fps: results.length / secs,
    inflight: limit, failed: results.filter(r => !r.ok).length,
    errors: [...new Set(results.filter(r => !r.ok).map(r => r.error))],
    classes: results.reduce((m, r) => (m[r.classification] = (m[r.classification] ?? 0) + 1, m), {}),
    lcdFirst: counts[0] ?? null, lcdLast: counts.at(-1) ?? null,
  };
}

const viewers = new Map();
let viewerId = 0;
function watchStart(cmd) {
  const ids = [];
  for (let i = 0; i < cmd.n; i++) {
    const id = ++viewerId;
    const v = { frames: 0, bytes: 0, first: 0, lastAt: 0, statuses: [], seqs: [], classes: {}, error: null, last: null };
    const ws = new WS(`wss://${host}/api/watch`, { headers: { Origin: `https://${host}` } });
    ws.on('unexpected-response', (_, r) => { v.error = `HTTP ${r.statusCode}`; });
    ws.on('error', e => { v.error ??= String(e.message); });
    ws.on('message', (data, binary) => {
      if (!binary) { v.statuses.push(JSON.parse(data.toString())); return; }
      const b = new Uint8Array(data);
      const now = Date.now();
      if (!v.first) v.first = now;
      v.lastAt = now; v.frames++; v.bytes += b.length; v.last = b;
      v.seqs.push(new DataView(b.buffer, b.byteOffset).getUint32(4));
      const l = ['bird', 'cat', 'dog', 'horse'][b[8]] ?? 'none';
      v.classes[l] = (v.classes[l] ?? 0) + 1;
      ws.send('ACK');
    });
    v.ws = ws;
    viewers.set(id, v);
    ids.push(id);
  }
  return { ids };
}
function watchStop(cmd) {
  const now = Date.now();
  const res = {};
  for (const id of cmd.ids) {
    const v = viewers.get(id);
    if (!v) continue;
    v.ws.close();
    viewers.delete(id);
    const secs = v.first ? (v.lastAt - v.first) / 1000 : 0;
    const gaps = v.seqs.length > 1 ? v.seqs.at(-1) - v.seqs[0] + 1 - v.seqs.length : 0;
    if (cmd.jpeg && v.last) writeFileSync(cmd.jpeg, v.last.subarray(12));
    res[id] = {
      frames: v.frames, fps: secs > 0 ? (v.frames - 1) / secs : 0, avgBytes: v.frames ? Math.round(v.bytes / v.frames) : 0,
      statuses: v.statuses, classes: v.classes, seqGaps: gaps, error: v.error,
      msSinceLastFrame: v.lastAt ? now - v.lastAt : null,
    };
  }
  return res;
}
function watchPeek(cmd) {
  const now = Date.now();
  const res = {};
  for (const id of cmd.ids) {
    const v = viewers.get(id);
    if (v) res[id] = { frames: v.frames, statuses: v.statuses, msSinceLastFrame: v.lastAt ? now - v.lastAt : null, error: v.error };
  }
  return res;
}

const rl = createInterface({ input: process.stdin });
for await (const line of rl) {
  if (!line.trim()) continue;
  const cmd = JSON.parse(line);
  try {
    if (cmd.op === 'send') out(await sendOne(cmd));
    else if (cmd.op === 'video') out(await video(cmd));
    else if (cmd.op === 'watch_start') out(watchStart(cmd));
    else if (cmd.op === 'watch_peek') out(watchPeek(cmd));
    else if (cmd.op === 'watch_stop') out(watchStop(cmd));
    else if (cmd.op === 'quit') { out({ ok: true }); break; }
    else out({ ok: false, error: `unknown op ${cmd.op}` });
  } catch (e) {
    out({ ok: false, error: String(e?.message ?? e) });
  }
}
dropCamera();
for (const v of viewers.values()) v.ws.close();
setTimeout(() => process.exit(0), 300);
