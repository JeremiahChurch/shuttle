// Agent restore isolation integration test. Usage: node test-agent-restore.mjs <candidate> [--native]
// Owns an ephemeral-port headless browser, isolated profile and synthetic
// extension. Never connects to an installed browser. The extension sessions API
// exercises the same TabRestoreService used by Ctrl-Shift-T without desktop keys.
import assert from 'node:assert/strict';
import {spawn} from 'node:child_process';
import {once} from 'node:events';
import {mkdir, mkdtemp, open, readFile, rm, writeFile} from 'node:fs/promises';
import http from 'node:http';
import {tmpdir} from 'node:os';
import {join, resolve} from 'node:path';
import {setTimeout as sleep} from 'node:timers/promises';

if (process.argv.length < 3 || process.argv.length > 4 ||
    (process.argv[3] && process.argv[3] !== '--native')) {
  console.error('usage: node test-agent-restore.mjs <candidate-binary> [--native]');
  process.exit(2);
}
const binary = resolve(process.argv[2]);
// Native chrome on a private software display, without desktop input/capture.
const display = process.argv[3] === '--native'
  ? ['--ozone-platform=headless', '--disable-gpu', '--in-process-gpu', '--ozone-override-screen-size=2200,1400']
  : ['--headless'];
const temp = await mkdtemp(join(tmpdir(), 'shuttle-restore-test-'));
const profile = join(temp, 'profile');
const extension = join(temp, 'extension');
await mkdir(extension);
await writeFile(join(extension, 'manifest.json'), JSON.stringify({
  manifest_version: 3, name: 'Shuttle restore isolation test', version: '1.0',
  permissions: ['tabs', 'sessions', 'tabGroups'],
  background: {service_worker: 'worker.js'},
}));
await writeFile(join(extension, 'worker.js'), 'chrome.runtime.onInstalled.addListener(() => {});');
await writeFile(join(extension, 'control.html'), '<title>Restore test control</title>');
const requests = [];
const documents = [];
const metricsFor = path => documents.filter(d => d.path === path);
const site = http.createServer((req, res) => {
  requests.push({path: req.url, cookie: req.headers.cookie || ''});
  res.setHeader('Cache-Control', 'no-store');
  if (req.url.startsWith('/metrics?')) {
    documents.push(Object.fromEntries(new URL(req.url, 'http://localhost').searchParams));
    res.writeHead(204).end();
    return;
  }
  res.setHeader('Content-Type', 'text/html');
  // Observe the initial document before a test client attaches or can repair
  // emulation. A late replay after navigation must not satisfy these checks.
  res.end('<meta name="viewport" content="width=device-width,initial-scale=1"><script>fetch("/metrics?"+new URLSearchParams({path:location.pathname,width:innerWidth,height:innerHeight,dpr:devicePixelRatio,screenWidth:screen.width,screenHeight:screen.height}))</script><title>Restore isolation probe</title><body>Local test only</body>');
});
await new Promise(resolve => site.listen(0, '127.0.0.1', resolve));
const local = `http://127.0.0.1:${site.address().port}`;
const log = await open(join(temp, 'browser.log'), 'w');
let browser;
let socket;
let base;
let rpcId = 0;
let checks = 0;
let passed = false;

function check(name, actual, expected) {
  assert.deepEqual(actual, expected, name);
  console.log(`ok ${++checks}: ${name}`);
}
async function until(fn, label) {
  for (let i = 0; i < 100; ++i) {
    const result = await fn();
    if (result) return result;
    await sleep(100);
  }
  throw new Error(`timeout: ${label}`);
}
async function connect(url) {
  assert.notEqual(new URL(url).port, '9333', 'never connect to the installed browser');
  const ws = new WebSocket(url);
  const pending = new Map();
  let id = 0;
  ws.onmessage = event => {
    const response = JSON.parse(event.data);
    const task = pending.get(response.id);
    if (!task) return;
    pending.delete(response.id);
    clearTimeout(task.timer);
    response.error ? task.reject(Error(JSON.stringify(response.error))) : task.resolve(response.result);
  };
  await Promise.race([once(ws, 'open'), sleep(10000).then(() => {throw Error('WebSocket timeout');})]);
  socket = ws;
  return (method, params = {}, sessionId) => new Promise((resolve, reject) => {
    const next = ++id;
    const timer = setTimeout(() => {pending.delete(next); reject(Error(`${method} timeout`));}, 10000);
    pending.set(next, {resolve, reject, timer});
    ws.send(JSON.stringify({id: next, method, params, ...(sessionId ? {sessionId} : {})}));
  });
}
async function mcp(name, args = {}) {
  const response = await fetch(base + '/mcp', {
    method: 'POST', signal: AbortSignal.timeout(10000),
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({jsonrpc: '2.0', id: ++rpcId, method: 'tools/call', params: {name, arguments: args}}),
  });
  const body = await response.json();
  assert.equal(response.status, 200);
  assert.ok(!body.error, JSON.stringify(body.error));
  assert.ok(!body.result.isError, JSON.stringify(body.result));
  return body.result.structuredContent;
}

try {
  browser = spawn(binary, [
    ...display, '--password-store=basic', '--disable-background-networking', '--no-first-run', '--no-default-browser-check', '--enable-automation',
    '--remote-debugging-port=0', `--user-data-dir=${profile}`,
    `--load-extension=${extension}`, `--disable-extensions-except=${extension}`, 'about:blank',
  ], {stdio: ['ignore', log.fd, log.fd]});
  let launchError;
  browser.on('error', error => {launchError = error;});
  const port = await until(async () => {
    if (launchError) throw launchError;
    assert.equal(browser.exitCode, null, 'owned test browser is alive');
    try {
      const port = (await readFile(join(profile, 'DevToolsActivePort'), 'utf8')).split('\n')[0];
      return /^\d+$/.test(port) ? port : false;
    } catch {return false;}
  }, 'owned browser port');
  assert.notEqual(port, '9333');
  base = `http://127.0.0.1:${port}`;
  const info = await (await fetch(base + '/json/version')).json();
  let send = await connect(info.webSocketDebuggerUrl);
  const command = await send('Browser.getBrowserCommandLine');
  assert.ok(command.arguments.includes(`--user-data-dir=${profile}`), 'verify profile ownership before mutations');
  const attach = async targetId => (await send('Target.attachToTarget', {targetId, flatten: true})).sessionId;
  const evaluate = async (sessionId, expression) => {
    const result = await send('Runtime.evaluate', {expression, returnByValue: true, awaitPromise: true, userGesture: true}, sessionId);
    assert.ok(!result.exceptionDetails, JSON.stringify(result.exceptionDetails));
    return result.result.value;
  };
  const worker = await until(async () => (await send('Target.getTargets')).targetInfos.find(t =>
    t.type === 'service_worker' && t.url.startsWith('chrome-extension://')), 'synthetic extension');
  const extensionId = new URL(worker.url).hostname;
  const control = (await send('Target.createTarget', {url: `chrome-extension://${extensionId}/control.html`})).targetId;
  const extensionSession = await attach(control);
  await until(() => evaluate(extensionSession, 'typeof chrome.sessions?.restore === "function"'), 'extension sessions API');
  const ext = expression => evaluate(extensionSession, expression);
  const recentlyClosed = paths => until(async () => {
    const entries = await ext('chrome.sessions.getRecentlyClosed({maxResults:25})');
    return entries.find(entry => {
      const tabs = entry.window?.tabs || (entry.tab ? [entry.tab] : []);
      return paths.every(path => tabs.some(tab => tab.url === local + path));
    });
  }, 'intended closed entry');
  const restore = entry => {
    const id = entry.window?.sessionId || entry.tab?.sessionId;
    assert.ok(id, 'restore names the captured historical entry');
    return ext(`chrome.sessions.restore(${JSON.stringify(id)}).then(x => ({ok:true, result:x}), e => ({ok:false, error:e.message}))`);
  };
  const tabAt = async path => (await ext('chrome.tabs.query({})')).find(t => t.url === local + path);
  const sessions = async () => (await mcp('list-sessions')).sessions;
  const agentTab = async (agent, path) => {
    for (const session of await sessions()) {
      const tab = session.tabs.find(t => t.url === local + path);
      if (tab && session.agent === agent) return {...tab, sessionId: session.sessionId};
    }
    return false;
  };
  const ordinary = (await send('Target.createTarget', {url: local + '/user'})).targetId;
  const ordinarySession = await attach(ordinary);
  await until(() => evaluate(ordinarySession, `location.pathname === '/user'`), 'ordinary page');
  await evaluate(ordinarySession, 'document.cookie="identity=user; Path=/"');
  check('ordinary tab starts unmuted', (await tabAt('/user')).mutedInfo.muted, false);
  await mcp('create-agent', {id: 'restore-one', audio: 'unmuted'});
  const one = await mcp('open-session', {agent: 'restore-one', idleTimeoutMinutes: 0});
  const page = await mcp('allocate-tab', {sessionId: one.sessionId, url: local + '/last', width: 1113, height: 900});
  const sid = await attach(page.targetId);
  await until(() => evaluate(sid, `location.pathname === '/last'`), 'agent page');
  await evaluate(sid, 'document.cookie="identity=agent; Path=/"; sessionStorage.probe="agent-session"');
  await until(() => metricsFor('/last').length >= 1, 'original initial document');
  const original = await tabAt('/last');
  assert.ok(original.groupId >= 0, 'setup agent tab is grouped');
  await ext(`chrome.tabs.remove(${original.id})`);
  await until(async () => !(await tabAt('/last')), 'last agent tab closes');
  check('last agent group disappeared', (await ext('chrome.tabGroups.query({})')).some(g => g.id === original.groupId), false);
  const lastClosed = await recentlyClosed(['/last']);
  await mcp('close-session', {sessionId: one.sessionId});
  await mcp('set-audio-settings', {muteAllAgents: true});
  check('master agent mute leaves ordinary sound alone', (await tabAt('/user')).mutedInfo.muted, false);
  await restore(lastClosed);
  const reopened = await until(() => agentTab('restore-one', '/last'), 'last tab gets new lease');
  check('closed session replaced', reopened.sessionId === one.sessionId, false);
  check('current master sound policy applied', reopened.audioMuted, true);
  const reopenedTab = await tabAt('/last');
  assert.ok(reopenedTab.groupId >= 0, 'restored agent tab is grouped');
  const restoredSession = await attach(reopened.targetId);
  await until(() => evaluate(restoredSession, `location.pathname === '/last'`), 'restored page loads');
  check('agent cookie restored', await evaluate(restoredSession, 'document.cookie'), 'identity=agent');
  check('agent session storage restored', await evaluate(restoredSession, 'sessionStorage.probe'), 'agent-session');
  check('viewport restored', await evaluate(restoredSession, '[innerWidth,innerHeight]'), [1113, 900]);
  const reloads = requests.filter(r => r.path === '/last');
  check('restore fetches uncached page', reloads.length > 1, true);
  check('first restored request uses agent cookie', reloads[1].cookie, 'identity=agent');
  await mcp('set-audio-settings', {muteAllAgents: false});
  check('clearing master agent mute leaves ordinary sound alone', (await tabAt('/user')).mutedInfo.muted, false);
  check('per-agent unmute survives restore', (await agentTab('restore-one', '/last')).audioMuted, false);

  await until(() => metricsFor('/last').length >= 2, 'first restored initial document');

  // Keep another live tab, change identity visuals, then restore the old tab.
  await mcp('allocate-tab', {sessionId: reopened.sessionId, url: local + '/sibling'});
  await send('Emulation.setDeviceMetricsOverride', {
    width: 480, height: 700, deviceScaleFactor: 2, mobile: true, scale: 0.75,
  }, restoredSession);
  check('direct CDP setup dimensions and DPR',
    await evaluate(restoredSession, '[innerWidth,innerHeight,devicePixelRatio]'), [480, 700, 2]);
  const mobileDocumentsBefore = metricsFor('/last').length;
  await ext(`chrome.tabs.remove(${reopenedTab.id})`);
  const renamedClosed = await recentlyClosed(['/last']);
  await mcp('update-agent', {id: 'restore-one', name: 'Current restored identity', color: 'blue'});
  await restore(renamedClosed);
  await until(() => agentTab('restore-one', '/last'), 'tab rejoins existing identity');
  const mobileTab = await agentTab('restore-one', '/last');
  await until(() => metricsFor('/last').length > mobileDocumentsBefore, 'mobile initial document');
  const mobileDocument = metricsFor('/last')[mobileDocumentsBefore];
  check('initial restored script has mobile policy',
    ['width', 'height', 'dpr', 'screenWidth', 'screenHeight'].map(k => Number(mobileDocument[k])),
    [480, 700, 2, 480, 700]);
  const mobileSession = await attach(mobileTab.targetId);
  await until(() => evaluate(mobileSession, `location.pathname === '/last'`), 'mobile restored page');
  check('direct CDP dimensions and DPR survive restore',
    await evaluate(mobileSession, '[innerWidth,innerHeight,devicePixelRatio]'), [480, 700, 2]);
  check('mobile viewport policy survives restore',
    await evaluate(mobileSession, '[screen.width,screen.height]'), [480, 700]);
  const identity = (await mcp('list-agents')).agents.find(a => a.id === 'restore-one');
  check('restore retains current name', identity.name, 'Current restored identity');
  check('restore retains current color', identity.color, 'blue');

  async function windowWithAgents(pathOne, pathTwo, agentTwo) {
    const window = await ext('chrome.windows.create({url:"about:blank",focused:true})');
    await ext(`chrome.windows.update(${window.id},{focused:true})`);
    const first = await mcp('allocate-tab', {sessionId: reopened.sessionId, url: local + pathOne});
    const firstSid = await attach(first.targetId);
    await until(() => evaluate(firstSid, `location.pathname === ${JSON.stringify(pathOne)}`), 'first window page');
    let firstTab = await tabAt(pathOne);
    assert.ok(firstTab.groupId >= 0, 'setup first tab has an agent group');
    if (firstTab.windowId !== window.id) {
      // Move the intact group, never briefly ungroup an agent tab.
      await ext(`chrome.tabGroups.move(${firstTab.groupId},{windowId:${window.id},index:-1})`);
      firstTab = await tabAt(pathOne);
    }
    assert.equal(firstTab.windowId, window.id, 'setup first agent is in the new window');
    await mcp('create-agent', {id: agentTwo});
    const secondSession = await mcp('open-session', {agent: agentTwo, idleTimeoutMinutes: 0});
    const second = await mcp('allocate-tab', {sessionId: secondSession.sessionId, url: local + pathTwo});
    const secondSid = await attach(second.targetId);
    await until(() => evaluate(secondSid, `location.pathname === ${JSON.stringify(pathTwo)}`), 'second window page');
    await evaluate(secondSid, 'document.cookie=' + JSON.stringify('identity=' + agentTwo + '; Path=/'));
    let secondTab = await tabAt(pathTwo);
    assert.ok(secondTab.groupId >= 0, 'setup second tab has an agent group');
    if (secondTab.windowId !== window.id) {
      await ext(`chrome.tabGroups.move(${secondTab.groupId},{windowId:${window.id},index:-1})`);
      secondTab = await tabAt(pathTwo);
    }
    assert.equal(secondTab.windowId, window.id, 'setup second agent shares closed window');
    assert.notEqual(firstTab.groupId, secondTab.groupId, 'setup identities have separate groups');
    await ext(`chrome.tabs.update(${secondTab.id},{active:true})`);
    for (const tab of await ext(`chrome.tabs.query({windowId:${window.id}})`)) {
      if (tab.url === 'about:blank') await ext(`chrome.tabs.remove(${tab.id})`);
    }
    await ext(`chrome.windows.remove(${window.id})`);
    await until(async () => !(await tabAt(pathOne)), 'agent window closes');
    return {window, entry: await recentlyClosed([pathOne, pathTwo])};
  }

  // A whole closed window preserves both independent identities and leases.
  const wholeWindow = await windowWithAgents('/window-one', '/window-two', 'restore-two');
  await restore(wholeWindow.entry);
  await until(() => agentTab('restore-one', '/window-one'), 'first agent window tab restored');
  await until(() => agentTab('restore-two', '/window-two'), 'second agent window tab restored');
  check('whole window restored together', (await tabAt('/window-one')).windowId, (await tabAt('/window-two')).windowId);
  check('whole window keeps agent buckets separate', (await tabAt('/window-one')).groupId === (await tabAt('/window-two')).groupId, false);
  const wholeFirst = await attach((await agentTab('restore-one', '/window-one')).targetId);
  const wholeSecond = await attach((await agentTab('restore-two', '/window-two')).targetId);
  await until(() => evaluate(wholeFirst, "location.pathname === '/window-one'"), 'first whole-window load');
  await until(() => evaluate(wholeSecond, "location.pathname === '/window-two'"), 'second whole-window load');
  check('whole window first agent cookie remains isolated', await evaluate(wholeFirst, 'document.cookie'), 'identity=agent');
  check('whole window second agent cookie remains isolated', await evaluate(wholeSecond, 'document.cookie'), 'identity=restore-two');

  // The selected agent is rejected; the protected ordinary home may survive.
  const mixedWindow = await windowWithAgents('/survivor', '/deleted-selected', 'restore-deleted');
  await mcp('delete-agent', {id: 'restore-deleted'});
  const rejectedCount = requests.filter(r => r.path === '/deleted-selected').length;
  await restore(mixedWindow.entry);
  await until(() => agentTab('restore-one', '/survivor'), 'selected deleted tab has survivor');
  const survivorWindow = (await tabAt('/survivor')).windowId;
  const activeSurvivors = await ext(`chrome.tabs.query({windowId:${survivorWindow},active:true})`);
  check('restored window has one active survivor', activeSurvivors.length, 1);
  check('selected deleted identity is not active', activeSurvivors[0].url === local + '/deleted-selected', false);
  check('deleted selected tab not recreated', !!(await tabAt('/deleted-selected')), false);
  check('deleted selected page sends no restored request', requests.filter(r => r.path === '/deleted-selected').length, rejectedCount);

  // All agent entries are rejected, including a new identity with the old id.
  // Shuttle's protected ordinary home tab is still eligible for restoration.
  const rejectedWindow = await windowWithAgents('/deleted-one', '/deleted-two', 'restore-all-deleted');
  await mcp('delete-agent', {id: 'restore-one'});
  await mcp('delete-agent', {id: 'restore-all-deleted'});
  await mcp('create-agent', {id: 'restore-one'});
  const windowsBefore = (await ext('chrome.windows.getAll({})')).length;
  const rejectedRequests = () => requests.filter(r =>
    r.path === '/deleted-one' || r.path === '/deleted-two').length;
  const countBefore = rejectedRequests();
  const rejectedRestore = await restore(rejectedWindow.entry);
  await sleep(500);
  check('ordinary home survives the rejected agent window', (await ext('chrome.windows.getAll({})')).length, windowsBefore + 1);
  assert.ok(rejectedRestore.ok && rejectedRestore.result.window, 'window restore reports its surviving ordinary home');
  const homeTabs = await ext(`chrome.tabs.query({windowId:${rejectedRestore.result.window.id}})`);
  check('rejected agent window restores only its ordinary home', homeTabs.map(t => t.url), ['chrome://agents/']);
  check('deleted identity page is absent', !!(await tabAt('/deleted-two')), false);
  check('recreated identity does not inherit old page', !!(await tabAt('/deleted-one')), false);
  check('all rejected pages send no requests', rejectedRequests(), countBefore);
  check('ordinary user cookie unchanged', await evaluate(ordinarySession, 'document.cookie'), 'identity=user');
  // Regression for session-startup metadata using obsolete group ids. Keep a
  // grouped agent tab open across a real process exit, unlike the smoke test
  // that closes its sessions before restarting.
  await mcp('create-agent', {id: 'restore-persist', audio: 'unmuted'});
  const persistentSession = await mcp('open-session', {agent: 'restore-persist', idleTimeoutMinutes: 0});
  const persistentPage = await mcp('allocate-tab', {sessionId: persistentSession.sessionId, url: local + '/persist', width: 777, height: 666});
  const persistentSid = await attach(persistentPage.targetId);
  await until(() => evaluate(persistentSid, "location.pathname === '/persist'"), 'persistent page');
  await until(() => metricsFor('/persist').length >= 1, 'persistent setup initial document');
  await evaluate(persistentSid, 'document.cookie="identity=persist; Path=/; Max-Age=3600"; sessionStorage.probe="persistent-agent-session"');
  await send('Emulation.setDeviceMetricsOverride', {
    width: 777, height: 666, deviceScaleFactor: 2, mobile: true, scale: 0.75,
  }, persistentSid);
  check('persistent setup has mobile policy',
    await evaluate(persistentSid, '[innerWidth,innerHeight,devicePixelRatio,screen.width,screen.height]'),
    [777, 666, 2, 777, 666]);
  const persistentDocumentsBefore = metricsFor('/persist').length;
  const stopped = once(browser, 'exit');
  await send('Browser.close').catch(() => {});
  await Promise.race([stopped, sleep(10000).then(() => {throw Error('owned browser restart close timed out');})]);
  assert.equal(browser.exitCode, 0);
  socket.close();
  await rm(join(profile, 'DevToolsActivePort'), {force: true});
  browser = spawn(binary, [
    ...display, '--password-store=basic', '--disable-background-networking',
    '--no-first-run', '--no-default-browser-check', '--enable-automation',
    '--restore-last-session', '--remote-debugging-port=0', `--user-data-dir=${profile}`,
    `--load-extension=${extension}`, `--disable-extensions-except=${extension}`,
  ], {stdio: ['ignore', log.fd, log.fd]});
  launchError = undefined;
  browser.on('error', error => {launchError = error;});
  const restartPort = await until(async () => {
    if (launchError) throw launchError;
    assert.equal(browser.exitCode, null, 'owned restarted browser is alive');
    assert.equal(browser.signalCode, null, 'owned restarted browser did not crash');
    try {
      const value = (await readFile(join(profile, 'DevToolsActivePort'), 'utf8')).split('\n')[0];
      return /^\d+$/.test(value) ? value : false;
    } catch {return false;}
  }, 'owned restart port');
  assert.notEqual(restartPort, '9333');
  base = `http://127.0.0.1:${restartPort}`;
  const restartInfo = await (await fetch(base + '/json/version')).json();
  send = await connect(restartInfo.webSocketDebuggerUrl);
  const restartedCommand = await send('Browser.getBrowserCommandLine');
  assert.ok(restartedCommand.arguments.includes(`--user-data-dir=${profile}`), 'verify restarted profile before mutations');
  const persistentTab = await until(() => agentTab('restore-persist', '/persist'), 'restart restores agent lease');
  await until(() => metricsFor('/persist').length > persistentDocumentsBefore, 'persistent initial document');
  const persistentDocument = metricsFor('/persist')[persistentDocumentsBefore];
  check('initial session-restored script has mobile policy',
    ['width', 'height', 'dpr', 'screenWidth', 'screenHeight'].map(k => Number(persistentDocument[k])),
    [777, 666, 2, 777, 666]);
  const restartedSid = await attach(persistentTab.targetId);
  await until(() => evaluate(restartedSid, "location.pathname === '/persist'"), 'restart page loads');
  check('full restart keeps agent cookie', await evaluate(restartedSid, 'document.cookie'), 'identity=persist');
  check('full restart keeps agent sessionStorage', await evaluate(restartedSid, 'sessionStorage.probe'), 'persistent-agent-session');
  check('full restart keeps mobile viewport',
    await evaluate(restartedSid, '[innerWidth,innerHeight,devicePixelRatio,screen.width,screen.height]'),
    [777, 666, 2, 777, 666]);
  check('full restart keeps current audio override', persistentTab.audioMuted, false);
  check('full restart request uses agent cookie', requests.filter(r => r.path === '/persist')[1].cookie, 'identity=persist');
  console.log(`PASS: ${checks} agent restore checks`);
  const exited = once(browser, 'exit');
  await send('Browser.close').catch(() => {});
  await Promise.race([exited, sleep(10000).then(() => {throw Error('owned test browser did not exit');})]);
  assert.equal(browser.exitCode, 0);
  browser = undefined;
  passed = true;
} finally {
  socket?.close();
  if (browser && browser.exitCode === null) {
    browser.kill('SIGTERM');
    await Promise.race([once(browser, 'exit'), sleep(5000)]);
  }
  site.closeAllConnections();
  await new Promise(resolve => site.close(resolve));
  await log.close();
  if (passed) await rm(temp, {recursive: true});
  else {
    await writeFile(join(temp, 'synthetic-requests.json'), JSON.stringify({requests, documents}, null, 2));
    console.error(`FAIL: evidence retained at ${temp}`);
  }
}
