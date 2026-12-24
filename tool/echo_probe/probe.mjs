// Measures echo on this computer's real speaker and microphone, in the real
// engine (tool/engine_probe.dart) or in Edge/Chrome for comparison.
//
//   flutter build windows --profile -t tool/engine_probe.dart
//   node tool/echo_probe/probe.mjs --target=app --scenario=page-webrtc
//
// --target    app (default), edge or chrome
// --scenario  page-webaudio | page-webrtc | external, and for the app also
//             share-external | share-page-webrtc | share-page-webaudio |
//             share-tab (the sound of another tab of the app) | extension
//             (loads a small extension and uses its developer console)
// --echo-all  start the app in its "cancel echo from all sound" mode
// --query     extra page options, e.g. "ns=1&agc=1&sharefirst=1&seconds=12";
//             "tone=3000&level=0.02" plays a quiet 3 kHz tone instead of the
//             noise and adds its level alone to each meter ("shareTone"),
//             for a computer that is playing something else; "meet=1" asks
//             for the share as Google Meet does
// --flags     extra engine command-line switches
// --volume    stimulus level, 0..1 (default 0.5)
// --sink      part of the name of the output to play on, when the default
//             output is not the speakers (e.g. headphones are plugged in)
//
// A speech-like noise plays for a few seconds, from the page or (external)
// from another program: a headless Edge.
import { spawn } from 'node:child_process';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const root = join(here, '..', '..');
const option = (name, fallback) => {
  const found = process.argv.find((a) => a.startsWith(`--${name}=`));
  return found ? found.slice(name.length + 3) : fallback;
};
const target = option('target', 'app');
const scenario = option('scenario', 'page-webaudio');
const query = option('query', '');
const flags = option('flags', '').split(' ').filter(Boolean);
const volume = Number(option('volume', '0.5'));
const sink = encodeURIComponent(option('sink', ''));
const timeoutMs = Number(option('timeout', '60')) * 1000;

// Ten seconds of band-limited noise in syllable-long bursts, 48 kHz mono.
function noiseWav() {
  const rate = 48000;
  const count = rate * 10;
  const samples = new Float64Array(count);
  let seed = 12345;
  const random = () => {
    seed = (seed * 1103515245 + 12345) & 0x7fffffff;
    return seed / 0x7fffffff;
  };
  let low = 0;
  let lower = 0;
  let on = true;
  let left = 0;
  let level = 0;
  for (let i = 0; i < count; i++) {
    if (left-- <= 0) {
      on = !on;
      left = rate * (on ? 0.15 + random() * 0.3 : 0.08 + random() * 0.15);
    }
    level += ((on ? 1 : 0) - level) * 0.003;
    const white = random() * 2 - 1;
    low += (white - low) * 0.35;      // ~3.4 kHz low-pass
    lower += (low - lower) * 0.04;    // ~300 Hz low-pass
    samples[i] = (low - lower) * level;
  }
  let peak = 0;
  for (const s of samples) peak = Math.max(peak, Math.abs(s));
  const wav = Buffer.alloc(44 + count * 2);
  wav.write('RIFF', 0);
  wav.writeUInt32LE(36 + count * 2, 4);
  wav.write('WAVEfmt ', 8);
  wav.writeUInt32LE(16, 16);
  wav.writeUInt16LE(1, 20);
  wav.writeUInt16LE(1, 22);
  wav.writeUInt32LE(rate, 24);
  wav.writeUInt32LE(rate * 2, 28);
  wav.writeUInt16LE(2, 32);
  wav.writeUInt16LE(16, 34);
  wav.write('data', 36);
  wav.writeUInt32LE(count * 2, 40);
  for (let i = 0; i < count; i++) {
    wav.writeInt16LE(Math.round((samples[i] / peak) * volume * 32767), 44 + i * 2);
  }
  return wav;
}

const wav = noiseWav();
const temp = mkdtempSync(join(tmpdir(), '6b_echo_'));
let player;
let tabPlaying = false;
let finish;
const finished = new Promise((r) => { finish = r; });

const server = createServer((request, response) => {
  const url = new URL(request.url, 'http://x');
  const body = [];
  request.on('data', (chunk) => body.push(chunk));
  request.on('end', () => {
    const text = Buffer.concat(body).toString();
    if (url.pathname === '/') {
      response.setHeader('content-type', 'text/html');
      return response.end(readFileSync(join(here, 'page.html')));
    }
    if (url.pathname === '/noise.wav') {
      response.setHeader('content-type', 'audio/wav');
      return response.end(wav);
    }
    if (url.pathname === '/play/start') {
      // Another program's sound: a browser outside the engine's process tree.
      player = browser(edge, `${origin()}/?scenario=player&sink=${sink}${more}`, 'player');
    } else if (url.pathname === '/play/stop') {
      stopTree(player);
    } else if (url.pathname === '/tab/start') {
      tabPlaying = true;
    } else if (url.pathname === '/tab/stop') {
      tabPlaying = false;
    } else if (url.pathname === '/tab/state') {
      return response.end(tabPlaying ? 'play' : 'stop');
    } else if (url.pathname === '/log') {
      console.error('page:', JSON.parse(text).text);
    } else if (url.pathname === '/report') {
      finish(JSON.parse(text));
    }
    response.end('ok');
  });
});
await new Promise((r) => server.listen(0, '127.0.0.1', r));
const origin = () => `http://127.0.0.1:${server.address().port}`;
const more = query ? `&${query}` : '';
const pageUrl = `${origin()}/?scenario=${scenario}&sink=${sink}${more}`;

const edge = 'C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe';
const chrome = 'C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe';
function browser(exe, url, profile, more = []) {
  return spawn(exe, [
    '--headless=new', `--user-data-dir=${join(temp, profile)}`, '--no-first-run',
    '--use-fake-ui-for-media-stream', '--autoplay-policy=no-user-gesture-required',
    ...more, url,
  ], {stdio: 'ignore'});
}
function stopTree(process_) {
  if (process_?.pid) spawn('taskkill', ['/pid', String(process_.pid), '/t', '/f'], {stdio: 'ignore'});
}

// A minimal Manifest V3 extension whose service worker says hello.
function probeExtension() {
  const folder = join(temp, 'extension');
  mkdirSync(folder);
  writeFileSync(join(folder, 'manifest.json'), JSON.stringify({
    manifest_version: 3, name: 'Probe', version: '1.0',
    background: {service_worker: 'worker.js'},
  }));
  writeFileSync(join(folder, 'worker.js'),
      'console.log("probe worker started");\n' +
      'setInterval(() => console.info("tick"), 400);\n');
  return folder;
}

let child;
if (target === 'app') {
  const env = {...process.env, PROBE_URL: pageUrl, PROBE_CACHE: join(temp, 'profile')};
  if (scenario === 'share-tab') env.PROBE_URL2 = `${origin()}/?scenario=tabplayer&sink=${sink}${more}`;
  if (process.argv.includes('--echo-all')) env.PROBE_ECHO_ALL = '1';
  if (scenario === 'extension') {
    env.PROBE_URL = 'about:blank';
    env.PROBE_EXTENSION = option('extension', '') || probeExtension();
    env.PROBE_REPORT = `${origin()}/report`;
  }
  child = spawn(join(root, 'build', 'windows', 'x64', 'runner', 'Profile', '6browser.exe'), flags, {
    env,
    stdio: 'ignore',
  });
} else {
  child = browser(target === 'edge' ? edge : chrome, pageUrl, 'profile', flags);
}

const result = await Promise.race([
  finished,
  new Promise((r) => setTimeout(() => r({scenario, error: 'timed out'}), timeoutMs)),
]);
stopTree(player);
stopTree(child);
server.close();
// The profiles made for this run, once the programs have let go of them.
process.on('exit', () => {
  try {
    rmSync(temp, {recursive: true, force: true, maxRetries: 8, retryDelay: 400});
  } catch {
    // Left for the system's temporary files cleanup.
  }
});

// Mean power of the windows, skipping the first |skip| (the canceller needs
// a moment to adapt).
const mean = (values, skip = 0) => {
  const used = (values || []).slice(skip);
  if (!used.length) return null;
  const power = used.reduce((sum, db) => sum + 10 ** (db / 10), 0) / used.length;
  return Math.round(10 * Math.log10(power) * 10) / 10;
};
if (scenario === 'extension') {
  console.log(JSON.stringify(result, null, 1));
  process.exit(result.error ? 1 : 0);
}
const summary = {target, scenario, query, flags: flags.join(' '), error: result.error,
  echoCancellation: result.cancelledSettings?.echoCancellation, applied: result.applied, lag: result.lag,
  shareAudio: result.shareAudio};
for (const name of Object.keys(result.during || {})) {
  summary[name] = {
    before: mean(result.before[name]),
    during: mean(result.during[name], 8),
    after: mean(result.after[name]),
  };
}
if (summary.raw && summary.aec) {
  summary.cancelledBy = Math.round((summary.raw.during - summary.aec.during) * 10) / 10;
}
console.log(JSON.stringify(summary));
if (process.argv.includes('--verbose')) console.log(JSON.stringify(result, null, 1));
process.exit(result.error ? 1 : 0);
