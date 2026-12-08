// Agent audio integration test. Usage: node scripts/test-agent-audio.mjs <built-binary>
// Owns two headless test launches and a new temporary profile. Never connects to
// an existing browser. Keeps the profile and log for inspection on failure.
import assert from 'node:assert/strict';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {mkdtemp, open, readFile, rm} from 'node:fs/promises';
import http from 'node:http';
import {tmpdir} from 'node:os';
import {join, resolve} from 'node:path';
import {setTimeout as sleep} from 'node:timers/promises';

if (process.argv.length !== 3) {
  console.error('usage: node test-agent-audio.mjs <built-binary>');
  process.exit(2);
}
const binary = resolve(process.argv[2]);
const temp = await mkdtemp(join(tmpdir(), 'shuttle-audio-test-'));
const profile = join(temp, 'profile');
const log = await open(join(temp, 'browser.log'), 'a');
const site = http.createServer((req, res) => {
  res.setHeader('Content-Type', 'text/html');
  res.end(`<title>Audio policy test</title><a id="popup" target="_blank" href="/child">Popup</a>`);
});
await new Promise(r => site.listen(0, '127.0.0.1', r));
const local = `http://127.0.0.1:${site.address().port}`;
let child;
let socket;
let passed = false;
let checks = 0;
let rpcId = 0;
let base;

function check(name, actual, expected) {
  assert.deepEqual(actual, expected, name);
  console.log(`ok ${++checks}: ${name}`);
}

async function connect(url) {
  const ws = new WebSocket(url);
  const pending = new Map();
  let id = 0;
  ws.onmessage = event => {
    const message = JSON.parse(event.data);
    if (pending.has(message.id)) {
      pending.get(message.id)(message);
      pending.delete(message.id);
    }
  };
  await Promise.race([once(ws, 'open'), sleep(10000).then(() => { throw new Error('WebSocket timeout'); })]);
  socket = ws;
  return async (method, params = {}, sessionId) => {
    const next = ++id;
    const response = new Promise(resolve => pending.set(next, resolve));
    ws.send(JSON.stringify({id: next, method, params, ...(sessionId ? {sessionId} : {})}));
    const message = await Promise.race([response, sleep(10000).then(() => { throw new Error(`${method} timeout`); })]);
    assert.ok(!message.error, JSON.stringify(message.error));
    return message.result;
  };
}

async function launch() {
  await rm(join(profile, 'DevToolsActivePort'), {force: true});
  child = spawn(binary, [
    '--headless', '--no-first-run', '--no-default-browser-check',
    '--enable-automation', '--remote-debugging-port=0', `--user-data-dir=${profile}`,
    'about:blank',
  ], {stdio: ['ignore', log.fd, log.fd]});
  let launchError;
  child.on('error', error => { launchError = error; });
  let port;
  for (let i = 0; i < 100; i++) {
    if (launchError) throw launchError;
    assert.equal(child.exitCode, null, 'owned test browser remains running');
    try {
      port = (await readFile(join(profile, 'DevToolsActivePort'), 'utf8')).split('\n')[0];
      if (/^\d+$/.test(port)) break;
    } catch {}
    await sleep(200);
  }
  assert.match(port || '', /^\d+$/, 'owned browser publishes its port');
  base = `http://127.0.0.1:${port}`;
  const version = await (await fetch(base + '/json/version')).json();
  const send = await connect(version.webSocketDebuggerUrl);
  const command = await send('Browser.getBrowserCommandLine');
  assert.ok(command.arguments.includes(`--user-data-dir=${profile}`), 'verify test profile before any mutations');
  return send;
}

async function stop(send) {
  const owned = child;
  const exited = once(owned, 'exit');
  await send('Browser.close').catch(() => {});
  await Promise.race([exited, sleep(10000).then(() => { throw new Error('owned browser did not exit'); })]);
  child = undefined;
  socket?.close();
  socket = undefined;
  assert.equal(owned.exitCode, 0, 'owned test browser exits cleanly');
}

async function mcp(name, args = {}) {
  const response = await fetch(base + '/mcp', {
    method: 'POST', signal: AbortSignal.timeout(10000),
    headers: {'Content-Type': 'application/json', Accept: 'application/json, text/event-stream'},
    body: JSON.stringify({jsonrpc: '2.0', id: ++rpcId, method: 'tools/call', params: {name, arguments: args}}),
  });
  const body = await response.json();
  assert.equal(response.status, 200);
  assert.ok(!body.error, JSON.stringify(body.error));
  if (body.result.isError) throw new Error(body.result.content[0].text);
  return body.result.structuredContent;
}
const settings = () => mcp('get-audio-settings');
const agent = async id => (await mcp('list-agents')).agents.find(a => a.id === id);
const tabs = async sessionId => (await mcp('list-sessions')).sessions.find(s => s.sessionId === sessionId).tabs;
const assertMuted = async (sessionId, muted) => {
  const list = await tabs(sessionId);
  assert.ok(list.length > 0);
  check(`all ${list.length} tabs muted=${muted}`, list.map(t => t.audioMuted), list.map(() => muted));
};

try {
  let send = await launch();
  check('fresh defaults', await settings(), {defaultMuted: true, muteAllAgents: false, overrides: []});
  await mcp('create-agent', {id: 'audio-inherit'});
  await mcp('create-agent', {id: 'audio-loud', audio: 'unmuted'});
  const one = await mcp('open-session', {agent: 'audio-inherit'});
  const two = await mcp('open-session', {agent: 'audio-inherit'});
  const loud = await mcp('open-session', {agent: 'audio-loud'});
  const page = await mcp('allocate-tab', {sessionId: one.sessionId, url: local});
  await mcp('allocate-tab', {sessionId: two.sessionId, url: local});
  await mcp('allocate-tab', {sessionId: loud.sessionId, url: local});
  await assertMuted(one.sessionId, true);
  await assertMuted(loud.sessionId, false);
  await mcp('navigate-tab', {targetId: page.targetId, url: local + '/navigated'});
  await assertMuted(one.sessionId, true);

  // A script-created noopener popup takes the same lease before navigation.
  const attached = await send('Target.attachToTarget', {targetId: page.targetId, flatten: true});
  for (let i = 0; i < 40; i++) {
    const ready = await send('Runtime.evaluate', {expression: "!!document.querySelector('#popup')", returnByValue: true}, attached.sessionId);
    if (ready.result.value) break;
    await sleep(100);
  }
  const popupResult = await send('Runtime.evaluate', {expression: "document.querySelector('#popup').click()", userGesture: true}, attached.sessionId);
  assert.ok(!popupResult.exceptionDetails);
  for (let i = 0; i < 40 && (await tabs(one.sessionId)).length < 2; i++) await sleep(100);
  check('popup joins the session', (await tabs(one.sessionId)).length, 2);
  await assertMuted(one.sessionId, true);

  // New pages through the scoped CDP endpoint use the same creation path.
  const browserSocket = socket;
  const sessionSend = await connect(one.cdpEndpoint);
  const sessionSocket = socket;
  await sessionSend('Target.createTarget', {url: local + '/cdp'});
  await assertMuted(one.sessionId, true);
  socket = browserSocket;

  await mcp('update-agent', {id: 'audio-inherit', audio: 'unmuted'});
  await assertMuted(one.sessionId, false);
  await assertMuted(two.sessionId, false);
  await mcp('allocate-tab', {sessionId: one.sessionId, url: local + '/new-unmuted'});
  await assertMuted(one.sessionId, false);
  await mcp('set-audio-settings', {muteAllAgents: true});
  await assertMuted(one.sessionId, true);
  await assertMuted(loud.sessionId, true);
  await mcp('set-audio-settings', {muteAllAgents: false});
  await assertMuted(one.sessionId, false);
  await mcp('update-agent', {id: 'audio-inherit', audio: 'default'});
  check('default removes the override', (await settings()).overrides.some(a => a.id === 'audio-inherit'), false);
  await assertMuted(one.sessionId, true);
  await mcp('set-audio-settings', {defaultMuted: false});
  await assertMuted(one.sessionId, false);
  await mcp('update-agent', {id: 'audio-inherit', audio: 'muted'});
  await assertMuted(one.sessionId, true);
  for (const args of [{defaultMuted: 'false'}, {defaultMuted: true, muteAllAgents: 1}]) {
    await assert.rejects(mcp('set-audio-settings', args), /must be a boolean/);
  }
  check('invalid settings are atomic', (await settings()).defaultMuted, false);
  for (const audio of [true, '', 'unknown']) {
    await assert.rejects(mcp('update-agent', {id: 'audio-inherit', audio}), /audio must be/);
    await assert.rejects(mcp('create-agent', {id: 'audio-invalid', audio}), /audio must be/);
  }
  check('invalid creates leave no agent', await agent('audio-invalid'), undefined);

  // WebUI reads the same settings and can reset an override to inheritance.
  const ui = await send('Target.createTarget', {url: 'chrome://agents', background: true});
  const uiAttached = await send('Target.attachToTarget', {targetId: ui.targetId, flatten: true});
  const evaluate = async expression => {
    const result = await send('Runtime.evaluate', {expression, awaitPromise: true, returnByValue: true}, uiAttached.sessionId);
    assert.ok(!result.exceptionDetails, JSON.stringify(result.exceptionDetails));
    return result.result.value;
  };
  for (let i = 0; i < 40; i++) {
    if (await evaluate("!!document.querySelector('agents-app')?.shadowRoot.querySelector('.agent[data-agent=audio-inherit]')")) break;
    await sleep(100);
  }
  check('WebUI reflects agent default', await evaluate("document.querySelector('agents-app').shadowRoot.querySelector('#defaultMutedToggle').checked"), false);
  check('WebUI saves agent sound', await evaluate(`(async () => {
    const app = document.querySelector('agents-app'); const root = app.shadowRoot;
    root.querySelector('.agent[data-agent=audio-inherit] .more').click();
    await app.updateComplete; root.querySelector('#menuEdit').click();
    await app.updateComplete; const select = root.querySelector('#agentAudio');
    select.value = 'default'; select.dispatchEvent(new Event('change'));
    await app.updateComplete; root.querySelector('#editSave').click();
    for (let i = 0; i < 40 && root.querySelector('#editDialog').open; i++) await new Promise(r => setTimeout(r, 100));
    return !root.querySelector('#editDialog').open;
  })()`), true);
  check('WebUI resets override', (await agent('audio-inherit')).audio, 'default');
  await assertMuted(one.sessionId, false);
  await evaluate("document.querySelector('agents-app').shadowRoot.querySelector('#defaultMutedToggle').click()");
  for (let i = 0; i < 40 && !(await settings()).defaultMuted; i++) await sleep(100);
  await assertMuted(one.sessionId, true);
  await mcp('update-agent', {id: 'audio-inherit', audio: 'muted'});
  const temporary = await mcp('create-agent', {throwaway: true, audio: 'unmuted'});
  check('throwaway override is available', (await agent(temporary.id)).audioMuted, false);
  check('override list includes temporary agents', (await settings()).overrides.find(a => a.id === temporary.id),
    {id: temporary.id, audio: 'unmuted', throwaway: true});
  await evaluate("document.querySelector('agents-app').shadowRoot.querySelector('#muteAllAgentsToggle').click()");
  for (let i = 0; i < 40 && !(await settings()).muteAllAgents; i++) await sleep(100);
  check('WebUI master mute saved', (await settings()).muteAllAgents, true);
  await assertMuted(loud.sessionId, true);
  await mcp('set-audio-settings', {defaultMuted: false, muteAllAgents: true});
  sessionSocket.close();
  await stop(send);

  const prefs = JSON.parse(await readFile(join(profile, 'Default', 'Preferences'), 'utf8'));
  check('throwaway override never stored', Object.hasOwn(prefs.shuttle.profiles, temporary.id), false);
  send = await launch();
  check('global settings survive restart', [(await settings()).defaultMuted, (await settings()).muteAllAgents], [false, true]);
  check('persistent override survives restart', (await agent('audio-loud')).audio, 'unmuted');
  check('throwaway agent is gone', await agent(temporary.id), undefined);
  const after = await mcp('open-session', {agent: 'audio-loud'});
  await mcp('allocate-tab', {sessionId: after.sessionId, url: local});
  await assertMuted(after.sessionId, true);
  await mcp('set-audio-settings', {muteAllAgents: false});
  await assertMuted(after.sessionId, false);
  await stop(send);
  passed = true;
  console.log(`${checks} checks passed. User-tab sound isolation also needs the manual check in AGENT-AUDIO.md.`);
} finally {
  socket?.close();
  // Only the child this test spawned can be terminated on failure.
  if (child && child.exitCode === null) child.kill('SIGTERM');
  site.close();
  await log.close();
  if (passed) await rm(temp, {recursive: true, force: true});
  else console.error(`Test artifacts retained in ${temp}`);
}
