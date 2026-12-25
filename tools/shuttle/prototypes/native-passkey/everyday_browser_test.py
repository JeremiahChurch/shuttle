#!/usr/bin/env python3
"""Everyday native passkey broker mode against the credential-free fixture.

Each case starts its own headless Shuttle with a throwaway profile, a random
debugging port and the private broker socket, like `vaultwirectl
native-broker run` does. No real 1Password data, credentials or signing.

  python3 -I everyday_browser_test.py --browser out/Release/chrome \
      --fixture /tmp/fixture --output /tmp/everyday-results [--case NAME]
"""
import argparse, json, shutil, socket, subprocess, tempfile, time, traceback, urllib.request
from pathlib import Path
from websockets.sync.client import connect

EXT = 'aeblfdkhhhdcdjpifhhbdiojplfjncoa'
AGENT = 'native-passkey-test'
OTHER = 'native-passkey-other'
ORIGIN = 'https://www.webauthn.me'
WITHHELD = 'not available to agent sessions'

p = argparse.ArgumentParser()
p.add_argument('--browser', type=Path, required=True)
p.add_argument('--fixture', type=Path, required=True)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--case', action='append')
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=True)


def http(port, path, payload=None):
    body = None if payload is None else json.dumps(payload).encode()
    req = urllib.request.Request(f'http://127.0.0.1:{port}{path}', body, {'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=8) as response:
        return json.load(response)


def mcp_raw(port, name, arguments):
    return http(port, '/mcp', {'jsonrpc': '2.0', 'id': 1, 'method': 'tools/call',
                               'params': {'name': name, 'arguments': arguments}})


def mcp(port, name, arguments):
    result = mcp_raw(port, name, arguments)['result']
    assert not result.get('isError'), f'{name} failed: {result}'
    return result.get('structuredContent', result)


def wait(predicate, seconds=8, step=.1):
    end = time.time() + seconds
    while time.time() < end:
        value = predicate()
        if value:
            return value
        time.sleep(step)
    return predicate()


class CDP:
    """A CDP connection; `url` picks the trusted browser endpoint or a lane's session route."""

    def __init__(self, url):
        self.ws = connect(url, open_timeout=8, max_size=None)
        self.sequence = 0

    def call(self, method, params=None, session=None):
        self.sequence += 1
        call_id = self.sequence
        packet = {'id': call_id, 'method': method, 'params': params or {}}
        if session:
            packet['sessionId'] = session
        self.ws.send(json.dumps(packet))
        while True:
            result = json.loads(self.ws.recv(timeout=8))
            if result.get('id') == call_id:
                return result

    def evaluate(self, session, expression):
        return self.call('Runtime.evaluate', {'expression': expression, 'returnByValue': True},
                         session).get('result', {}).get('result', {}).get('value')

    def close(self):
        self.ws.close()


class Run:
    def __init__(self, name):
        self.profile = Path(tempfile.mkdtemp(prefix=name + '-', dir=a.output))
        (self.profile / 'Default').mkdir()
        agents = {AGENT: {'name': 'Synthetic protected', 'extensions': {EXT: True}},
                  OTHER: {'name': 'Synthetic unprotected', 'extensions': {EXT: True}}}
        (self.profile / 'Default/Preferences').write_text(json.dumps({'shuttle': {'profiles': agents}}))
        self.broker, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.broker.settimeout(8)
        self.log = (self.profile / 'browser.log').open('wb')
        self.browser = subprocess.Popen(
            [str(a.browser.resolve()), '--headless=new', '--user-data-dir=' + str(self.profile),
             '--remote-debugging-address=127.0.0.1', '--remote-debugging-port=0',
             '--load-extension=' + str(a.fixture.resolve()),
             '--shuttle-native-passkey-fd=' + str(child.fileno()), '--shuttle-native-passkey-fixture',
             '--no-first-run', '--no-default-browser-check'],
            pass_fds=(child.fileno(),), stdout=self.log, stderr=self.log)
        child.close()
        assert wait(lambda: self.browser.poll() is None and (self.profile / 'DevToolsActivePort').exists(), 15)
        self.port = int((self.profile / 'DevToolsActivePort').read_text().splitlines()[0])
        assert self.port != 9333
        self.cdp = CDP(http(self.port, '/json/version')['webSocketDebuggerUrl'])
        self.tabs = {}

    def send(self, request):
        self.broker.send(json.dumps(request).encode())
        return json.loads(self.broker.recv(65536))

    def receive(self, seconds=8):
        self.broker.settimeout(seconds)
        try:
            return json.loads(self.broker.recv(65536))
        finally:
            self.broker.settimeout(8)

    def status(self):
        return self.send({'operation': 'status'})

    def open_tab(self, agent):
        session = mcp(self.port, 'open-session', {'agent': agent})['sessionId']
        target = mcp(self.port, 'allocate-tab', {'sessionId': session, 'url': 'about:blank'})['targetId']
        attached = self.cdp.call('Target.attachToTarget', {'targetId': target, 'flatten': True})['result']['sessionId']
        tab = {'agent': agent, 'session': session, 'target': target, 'cdp': attached}
        self.load(tab)
        return tab

    def load(self, tab):
        self.cdp.call('Page.navigate', {'url': ORIGIN + '/'}, tab['cdp'])
        assert wait(lambda: self.cdp.evaluate(tab['cdp'], 'document.readyState') == 'complete'
                    and self.cdp.evaluate(tab['cdp'], 'document.documentElement.dataset.fixtureContentReady') == '1', 20)

    def scope(self, tab):
        return {'agent': tab['agent'], 'session': tab['session'], 'target': tab['target']}

    def post(self, tab, message):
        self.cdp.evaluate(tab['cdp'], 'window.postMessage(' + json.dumps(message) + ',"*")')

    def page(self, tab, key):
        return self.cdp.evaluate(tab['cdp'], f'document.documentElement.dataset.{key} || ""')

    def prompt_shown(self, tab):
        return self.cdp.evaluate(tab['cdp'], '!!document.getElementById("native-prototype-fixture")')

    def worker(self):
        targets = self.cdp.call('Target.getTargets')['result']['targetInfos']
        sw = [t for t in targets if t['type'] == 'service_worker' and EXT in t['url']]
        if not sw:
            return None
        return self.cdp.call('Target.attachToTarget', {'targetId': sw[0]['targetId'], 'flatten': True})['result']['sessionId']

    def gate_off(self):
        return wait(lambda: not self.status().get('gate_busy') and self.status().get('ceremony') is None, 20)

    def click_in_extension_frame(self, path_part):
        """Trusted click inside a fixture prompt frame, as a lane or JC might after the ceremony."""
        targets = self.cdp.call('Target.getTargets')['result']['targetInfos']
        frames = [t for t in targets if t['type'] == 'iframe' and path_part in t['url']]
        assert frames, f'no frame {path_part}'
        frame = self.cdp.call('Target.attachToTarget', {'targetId': frames[-1]['targetId'], 'flatten': True})['result']['sessionId']
        self.cdp.evaluate(frame, 'document.querySelector("button").click()')

    def close(self):
        try:
            self.cdp.close()
        except Exception:
            pass
        self.browser.terminate()
        try:
            self.browser.wait(10)
        except subprocess.TimeoutExpired:
            self.browser.kill()
        self.broker.close()
        self.log.close()


def ready(run, protect=(AGENT,)):
    state = wait(lambda: run.status()['status'] == 'ready' and run.status(), 15)
    assert state and state['status'] == 'ready', run.status()
    assert run.send({'operation': 'protect-agents', 'agents': list(protect)})['status'] == 'ok'


def login(run, tab, mode='one', pick=0):
    """One login ceremony; returns the approve outcome (approved or a refusal)."""
    arm = run.send({'operation': 'arm', 'kind': 'login', 'origin': ORIGIN, **run.scope(tab)})
    assert arm['status'] == 'armed', arm
    assert wait(lambda: run.status()['ceremony']['gate'] == 'ready', 15), run.status()
    run.post(tab, {'nativePrototypeFixture': mode})
    inspect = {'operation': 'inspect', **run.scope(tab)}
    # stale_request: also while the prompt's own frame loads. The broker keeps polling through it too.
    polling = ('waiting_for_request', 'prompt_pending', 'stale_request')
    meta = wait(lambda: (lambda m: m if m['status'] not in polling else None)(run.send(inspect)), 10)
    return meta or run.send(inspect)


def approve(run, tab, meta, candidate):
    reply = run.send({'operation': 'approve', **run.scope(tab), 'request_handle': meta['request_handle'], 'candidate': candidate})
    if reply['status'] != 'delivery_pending':
        return reply['status']
    return run.receive()['status']


def finish(run):
    assert run.send({'operation': 'finish'})['status'] in ('ok', 'finished', 'idle'), run.status()
    assert run.gate_off(), run.status()


# ---------------------------------------------------------------- cases

def case_stock_outside(run):
    """Outside a ceremony: unprotected agents use passkeys stock; protected agents are refused."""
    ready(run)
    other = run.open_tab(OTHER)
    run.post(other, {'nativePrototypeFixture': 'one'})
    assert wait(lambda: run.prompt_shown(other)), 'unprotected agent prompt did not open'
    protected = run.open_tab(AGENT)
    run.post(protected, {'nativePrototypeFixture': 'one'})
    time.sleep(1.5)
    assert not run.prompt_shown(protected), 'protected agent passkey request passed outside a ceremony'
    assert run.status()['ceremony'] is None


def case_login_twice(run):
    """Two sign-ins in one browser run, each with its own approval."""
    ready(run)
    tab = run.open_tab(AGENT)
    for round_ in range(2):
        meta = login(run, tab)
        assert meta['status'] == 'ok' and meta['candidate_count'] == 1, meta
        assert approve(run, tab, meta, meta['candidates'][0]) == 'approved'
        assert wait(lambda: run.page(tab, 'fixtureSelected') == '1'), f'round {round_}: not signed'
        assert run.status()['ceremony']['signing_permit_consumed'] is True
        finish(run)
        run.load(tab)


def case_two_candidates(run):
    """Two matching passkeys: the granted one is used; an unlisted one is refused."""
    ready(run)
    tab = run.open_tab(AGENT)
    meta = login(run, tab, 'two')
    assert meta['status'] == 'ok' and meta['candidate_count'] == 2, meta
    fake = {**meta['candidates'][1], 'item_id': 'not-listed'}
    assert approve(run, tab, meta, fake) == 'refused'
    assert approve(run, tab, meta, meta['candidates'][1]) == 'approved'
    assert wait(lambda: run.page(tab, 'fixtureSelected') == '1')
    finish(run)


def case_changes(run):
    """An item, account or lock change during the prompt refuses the approval."""
    ready(run)
    tab = run.open_tab(AGENT)
    for mode in ['items-update', 'accounts-update', 'lock-update']:
        meta = login(run, tab, mode)
        time.sleep(1)
        after = run.send({'operation': 'inspect', **run.scope(tab)})
        assert after['status'] != 'ok', (mode, after)
        if meta.get('request_handle'):
            assert approve(run, tab, meta, meta['candidates'][0]) != 'approved', mode
        assert run.page(tab, 'fixtureSelected') == '', mode
        finish(run)
        run.load(tab)


def case_forged_then_recover(run):
    """A click the broker did not approve is refused; the next ceremony still works."""
    ready(run)
    tab = run.open_tab(AGENT)
    arm = run.send({'operation': 'arm', 'kind': 'login', 'origin': ORIGIN, **run.scope(tab)})
    assert arm['status'] == 'armed', arm
    assert wait(lambda: run.status()['ceremony']['gate'] == 'ready', 15)
    run.post(tab, {'nativePrototypeFixture': 'forged'})
    time.sleep(2)
    assert run.page(tab, 'fixtureSelected') == '', 'forged click signed'
    assert run.status()['ceremony']['signing_permit_consumed'] is False
    finish(run)
    run.load(tab)
    meta = login(run, tab)
    assert meta['status'] == 'ok', meta
    assert approve(run, tab, meta, meta['candidates'][0]) == 'approved'
    assert wait(lambda: run.page(tab, 'fixtureSelected') == '1', 15), 'no recovery after worker stop'
    finish(run)


def case_lane_filter(run):
    """Lanes never reach extension targets, and lose only the tab being approved."""
    ready(run)
    tab = run.open_tab(AGENT)
    lane = CDP(f'ws://127.0.0.1:{run.port}/devtools/session/{tab["session"]}')
    try:
        page = lane.call('Target.attachToTarget', {'targetId': tab['target'], 'flatten': True})['result']['sessionId']
        assert lane.evaluate(page, '1+1') == 2
        meta = login(run, tab)
        assert meta['status'] == 'ok', meta
        targets = run.cdp.call('Target.getTargets')['result']['targetInfos']
        frame = [t for t in targets if t['type'] == 'iframe' and t['url'].startswith('chrome-extension://')]
        assert frame, 'fixture prompt frame not found'
        seen = lane.call('Target.getTargets')['result']['targetInfos']
        assert not [t for t in seen if t['url'].startswith('chrome-extension://')], 'lane sees extension targets'
        refused = lane.call('Target.attachToTarget', {'targetId': frame[0]['targetId'], 'flatten': True})
        assert 'error' in refused, refused
        blocked = lane.call('Runtime.evaluate', {'expression': '1'}, page)
        assert WITHHELD in blocked.get('error', {}).get('message', ''), blocked
        tool = mcp_raw(run.port, 'capture-tab', {'targetId': tab['target']})
        assert 'error' in tool or tool.get('result', {}).get('isError'), tool
        assert approve(run, tab, meta, meta['candidates'][0]) == 'approved'
        finish(run)
        assert lane.evaluate(page, '2+2') == 4, 'lane did not get its tab back'
    finally:
        lane.close()


def case_registration(run, mode='registration-ok'):
    """Save a new passkey into the granted vault; a different vault is refused."""
    ready(run)
    tab = run.open_tab(AGENT)
    worker = run.worker()
    assert worker, 'fixture worker not found'
    run.cdp.evaluate(worker, "globalThis.registrationSaves=0;globalThis.registrationSeen=false;"
        "chrome.runtime.onMessage.addListener((message,sender,reply)=>{if(message.name==='create-credential'){globalThis.registrationSeen=true;globalThis.registrationReply=reply;return true;}});"
        "chrome.runtime.onConnect.addListener(port=>{if(!port.name.startsWith('passkey-save-prompt/'))return;"
        "port.postMessage({type:'new-passkey-data',data:{defaultSuggestedVaultId:{accountUuid:'FAKEACCOUNT',vaultUuid:'" +
        ('defaultvault' if mode in ('registration-choose', 'registration-stuck') else 'fakevault') + "'}}});"
        "port.onMessage.addListener(message=>{if(message.type==='new-passkey-save'||message.type==='update-passkey-save'){globalThis.registrationSaves++;"
        "globalThis.registrationReply({type:'Success',data:{type:'create-credential-success'}});port.postMessage({type:'passkey-register-success',data:{}});}});});")
    arm = run.send({'operation': 'arm', 'kind': 'register', 'origin': ORIGIN, **run.scope(tab),
                    'account': 'FAKEACCOUNT', 'vault': 'fakevault', 'vault_title': 'Fixture vault'})
    assert arm['status'] == 'armed', arm
    run.post(tab, {'fixtureRegistration': True})
    assert wait(lambda: run.cdp.evaluate(worker, 'globalThis.registrationSeen') is True), 'create-credential not delivered'
    run.cdp.evaluate(tab['cdp'], "(()=>{const e=document.createElement('iframe');e.src='chrome-extension://" + EXT +
                     "/inline/notification/notification.html?mode=" + mode + "';document.body.appendChild(e)})()")
    saved = wait(lambda: (lambda r: r if r['status'] == 'registration_ui_pending' else None)(
        run.send({'operation': 'register-save', **run.scope(tab)})), 10)
    assert saved, run.status()
    if mode in ('registration-ok', 'registration-choose'):
        assert wait(lambda: run.status()['ceremony']['registration'] == 'completed', 10), run.status()
        assert run.cdp.evaluate(worker, 'globalThis.registrationSaves') == 1
    else:
        time.sleep(2)
        assert run.cdp.evaluate(worker, 'globalThis.registrationSaves') == 0, 'save to another vault passed'
        assert run.status()['ceremony']['registration'] != 'completed'
        if mode == 'registration-stuck':
            assert run.status()['ceremony']['registration'] == 'failed:vault_not_selected', run.status()
    finish(run)


def case_registration_choose_vault(run):
    """The granted vault is not 1Password's default: Shuttle picks it in the menu."""
    case_registration(run, 'registration-choose')


def case_registration_vault_not_selected(run):
    """When the vault menu ignores the choice, Shuttle does not press Save."""
    case_registration(run, 'registration-stuck')
    # case_registration's else branch: no save reached the worker.


def case_registration_wrong_vault(run):
    case_registration(run, 'registration-wrong-vault')


def case_broker_gone(run):
    """When the broker disappears, the ceremony ends and the gate is released."""
    ready(run)
    tab = run.open_tab(AGENT)
    meta = login(run, tab)
    assert meta['status'] == 'ok', meta
    run.broker.close()
    time.sleep(3)
    run.cdp.evaluate(tab['cdp'], '1')  # browser still alive
    assert run.page(tab, 'fixtureSelected') == ''
    assert run.browser.poll() is None


def case_login_prompt_after_finish(run):
    """A sign-in prompt that outlives its ceremony cannot be used."""
    ready(run)
    tab = run.open_tab(AGENT)
    meta = login(run, tab)
    assert meta['status'] == 'ok', meta
    finish(run)
    run.click_in_extension_frame('universal-sign-on')
    time.sleep(1.5)
    assert run.page(tab, 'fixtureSelected') == '', 'stale prompt signed after finish'


def case_registration_prompt_after_finish(run):
    """A save prompt that outlives its ceremony cannot save."""
    ready(run)
    tab = run.open_tab(AGENT)
    worker = run.worker()
    run.cdp.evaluate(worker, "globalThis.registrationSaves=0;"
        "chrome.runtime.onMessage.addListener((message,sender,reply)=>{if(message.name==='create-credential'){globalThis.registrationReply=reply;return true;}});"
        "chrome.runtime.onConnect.addListener(port=>{if(!port.name.startsWith('passkey-save-prompt/'))return;"
        "port.onMessage.addListener(message=>{if(message.type==='new-passkey-save')globalThis.registrationSaves++;});});")
    arm = run.send({'operation': 'arm', 'kind': 'register', 'origin': ORIGIN, **run.scope(tab),
                    'account': 'FAKEACCOUNT', 'vault': 'fakevault', 'vault_title': 'Fixture vault'})
    assert arm['status'] == 'armed', arm
    run.post(tab, {'fixtureRegistration': True})
    run.cdp.evaluate(tab['cdp'], "(()=>{const e=document.createElement('iframe');e.src='chrome-extension://" + EXT +
                     "/inline/notification/notification.html?mode=registration-ok';document.body.appendChild(e)})()")
    assert wait(lambda: run.status()['ceremony']['registration'] == 'prompt', 10), run.status()
    time.sleep(1)
    finish(run)
    run.click_in_extension_frame('notification')
    time.sleep(1.5)
    assert run.cdp.evaluate(worker, 'globalThis.registrationSaves') == 0, 'stale save prompt saved after finish'


CASES = {name[5:].replace('_', '-'): fn for name, fn in globals().items() if name.startswith('case_')}

results = {}
for name in a.case or list(CASES):
    run = None
    try:
        run = Run(name)
        CASES[name](run)
        results[name] = 'pass'
    except Exception as error:
        results[name] = f'fail: {type(error).__name__}: {error}'[:600]
        (a.output / f'{name}.trace.txt').write_text(traceback.format_exc())
    finally:
        if run:
            run.close()
    print(name, results[name], flush=True)

(a.output / 'everyday-results.json').write_text(json.dumps(results, indent=2))
raise SystemExit(0 if all(v == 'pass' for v in results.values()) else 1)
