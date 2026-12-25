// --shuttle-refuse-remote-quit: a debugging client can't end the browser, a signal still does.
// Usage: node scripts/test-refuse-remote-quit.mjs <shuttle binary>   (headless, own temp profiles)
import { spawn } from 'node:child_process';
import { existsSync, mkdtempSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const bin = process.argv[2];
if (!bin) { console.error('usage: test-refuse-remote-quit.mjs <shuttle binary>'); process.exit(2); }
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
let failed = 0;
const check = (name, ok, detail = '') => { if (!ok) failed++; console.log(`${ok ? 'ok  ' : 'FAIL'} ${name}${detail && ` - ${detail}`}`); };

async function start(...flags) {
  const dir = mkdtempSync(join(tmpdir(), 'shuttle-quit.'));
  const child = spawn(bin, ['--headless', `--user-data-dir=${dir}`, '--remote-debugging-port=0', '--no-first-run',
    ...flags, 'about:blank'], { stdio: 'ignore' });
  const file = join(dir, 'DevToolsActivePort');
  for (let i = 0; i < 120; i++) {
    const port = existsSync(file) && readFileSync(file, 'utf8').split('\n')[0];
    const v = port && await fetch(`http://127.0.0.1:${port}/json/version`).then((r) => r.json()).catch(() => null);
    if (v) return { dir, child, ws: v.webSocketDebuggerUrl };
    await sleep(250);
  }
  child.kill('SIGKILL');
  throw new Error('browser not ready');
}
const running = (b) => b.child.exitCode === null && b.child.signalCode === null;
const ended = async (b, ms) => { for (let t = 0; t < ms && running(b); t += 100) await sleep(100); return !running(b); };
const send = (url, method, params = {}) => new Promise((resolve) => {
  const ws = new WebSocket(url);
  const done = (r) => { clearTimeout(timer); ws.close(); resolve(r); };
  const timer = setTimeout(() => done({ timeout: true }), 8000);
  ws.onopen = () => ws.send(JSON.stringify({ id: 1, method, params }));
  ws.onmessage = (e) => { const m = JSON.parse(e.data); if (m.id === 1) done(m); };
  ws.onclose = ws.onerror = () => done({ closed: true });
});

const b = await start('--shuttle-refuse-remote-quit');
try {
  for (const method of ['Browser.close', 'Browser.crash']) {
    const r = await send(b.ws, method);
    check(`${method} answers with an error`, /refused/.test(r.error?.message ?? ''), JSON.stringify(r));
    check(`${method} leaves the browser running`, !(await ended(b, 3000)));
  }
  for (const url of ['chrome://quit/', 'chrome://restart/']) {
    await send(b.ws, 'Target.createTarget', { url });
    check(`a tab on ${url} leaves the browser running`, !(await ended(b, 3000)));
  }
  const v = await send(b.ws, 'Browser.getVersion');
  check('other browser commands still work', !!v.result?.product, v.result?.product);
  b.child.kill('SIGTERM');
  check('SIGTERM still ends the browser', await ended(b, 20000));
} finally { if (running(b)) b.child.kill('SIGKILL'); await sleep(300); rmSync(b.dir, { recursive: true, force: true }); }

// Without the switch nothing changes.
const c = await start();
try {
  await send(c.ws, 'Browser.close');
  check('without the switch Browser.close ends the browser', await ended(c, 20000));
} finally { if (running(c)) c.child.kill('SIGKILL'); await sleep(300); rmSync(c.dir, { recursive: true, force: true }); }
console.log(failed ? `${failed} FAILED` : 'ALL OK');
process.exit(failed ? 1 : 0);
