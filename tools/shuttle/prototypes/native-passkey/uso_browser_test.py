#!/usr/bin/env python3
"""Isolated USO metadata/action and pre-signing gate tests, without credentials."""
import argparse, json, os, shutil, socket, subprocess, tempfile, time, urllib.request
from pathlib import Path
from websockets.sync.client import connect

EXT = 'aeblfdkhhhdcdjpifhhbdiojplfjncoa'
p = argparse.ArgumentParser()
p.add_argument('--browser', type=Path, required=True)
p.add_argument('--fixture', type=Path, required=True)
p.add_argument('--output', type=Path, required=True)
p.add_argument('--vaultwirectl', type=Path)
p.add_argument('--case', action='append')
a = p.parse_args()
a.output.mkdir(parents=True, exist_ok=True)

def http(port, path, payload=None):
    body = None if payload is None else json.dumps(payload).encode()
    req = urllib.request.Request(f'http://127.0.0.1:{port}{path}', body, {'Content-Type':'application/json'})
    with urllib.request.urlopen(req, timeout=8) as response:
        return json.load(response)

def mcp(port, name, arguments):
    result = http(port, '/mcp', {'jsonrpc':'2.0', 'id':1, 'method':'tools/call', 'params':{'name':name,'arguments':arguments}})['result']
    assert not result.get('isError'), 'fixture setup failed'
    return result.get('structuredContent', result)

class CDP:
    def __init__(self, port):
        self.ws = connect(http(port, '/json/version')['webSocketDebuggerUrl'], open_timeout=8)
        self.sequence = 0
    def call(self, method, params=None, session=None):
        self.sequence += 1
        packet = {'id':self.sequence,'method':method,'params':params or {}}
        if session:
            packet['sessionId'] = session
        self.ws.send(json.dumps(packet))
        while True:
            result = json.loads(self.ws.recv(timeout=8))
            if result.get('id') == self.sequence:
                return result
    def evaluate(self, session, expression):
        return self.call('Runtime.evaluate', {'expression':expression,'returnByValue':True}, session).get('result',{}).get('result',{}).get('value')
    def close(self):
        self.ws.close()

def check(mode):
    profile = Path(tempfile.mkdtemp(prefix=mode+'-', dir=a.output))
    (profile/'Default').mkdir()
    (profile/'Default/Preferences').write_text(json.dumps({'shuttle':{'profiles':{'native-passkey-test':{'name':'Synthetic USO probe','extensions':{EXT:True}}}}}))
    parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    parent.settimeout(8)
    fixture = a.fixture
    if mode in ['version','structured','bad-pin']:
        fixture = profile/'extension'
        shutil.copytree(a.fixture, fixture)
        manifest = json.loads((fixture/'manifest.json').read_text())
        if mode == 'version': manifest['version'] = '99.0'
        if mode == 'structured': manifest['message_serialization'] = 'structured_clone'
        (fixture/'manifest.json').write_text(json.dumps(manifest))
        if mode == 'bad-pin':
            with (fixture/'background/background.js').open('a') as f: f.write('\n// unreviewed\n')
    log = (profile/'browser.log').open('wb')
    browser = subprocess.Popen([str(a.browser.resolve()), '--headless=new', '--user-data-dir='+str(profile), '--remote-debugging-address=127.0.0.1', '--remote-debugging-port=0', '--load-extension='+str(fixture.resolve()), '--shuttle-native-passkey-fd='+str(child.fileno()), '--shuttle-native-passkey-fixture', '--no-first-run', '--no-default-browser-check'], pass_fds=(child.fileno(),), stdout=log, stderr=log)
    child.close()
    cdp = None
    try:
        for _ in range(150):
            assert browser.poll() is None, 'browser exited'
            if (profile/'DevToolsActivePort').exists(): break
            time.sleep(.1)
        port = int((profile/'DevToolsActivePort').read_text().splitlines()[0])
        assert port != 9333
        def private(request):
            parent.send(json.dumps(request).encode())
            return json.loads(parent.recv(65536))
        session = mcp(port, 'open-session', {'agent':'native-passkey-test'})['sessionId']
        tab = mcp(port, 'allocate-tab', {'sessionId':session,'url':'about:blank'})['targetId']
        cdp = CDP(port)
        attached = cdp.call('Target.attachToTarget', {'targetId':tab,'flatten':True})['result']['sessionId']
        cdp.call('Page.navigate', {'url':'https://www.webauthn.me/'}, attached)
        for _ in range(100):
            if cdp.evaluate(attached, 'document.readyState') == 'complete': break
            time.sleep(.1)
        # No external credentials, keys, WebAuthn calls or signing APIs.
        time.sleep(.5)
        ready = {}
        for _ in range(80):
            ready = private({'operation':'status'})
            if ready['status'] == 'ready': break
            time.sleep(.1)
        if mode in ['version','bad-pin']:
            assert ready['status'] == 'not_ready', ready
            return
        assert ready['status'] == 'ready', ready
        request = {'operation':'inspect','agent':'native-passkey-test','session':session,'target':tab}
        fixture_mode = mode if mode in ['two','hidden-two','missing-id','wrong-id','conditional-entry','autofill','pending','fill-state','error','auto-sign','forged','alternate','settings-mutation','unknown-action','conditional','wrong-signing-route','double-sign','legacy-sign','expired-action','out-of-order','items-update','accounts-update','lock-update','null-result','malformed-row','expired-signing','disconnect-signing','filtered-request','post-selection-refresh'] else 'one'
        if mode == 'broker-wrong-id': fixture_mode = 'wrong-id'
        cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:'+json.dumps(fixture_mode)+'},"*")')
        metadata = {}
        for _ in range(35):
            metadata = private(request)
            if metadata['status'] == 'ok' or (mode in ['auto-sign','legacy-sign'] and metadata['status'] == 'stock_signing_gate_unavailable'): break
            time.sleep(.1)
        if mode in ['auto-sign','legacy-sign']:
            assert metadata['status'] == 'stock_signing_gate_unavailable', metadata
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            return
        if mode in ['missing-id','conditional-entry','autofill','pending','fill-state','error','conditional','structured','null-result','malformed-row','filtered-request']:
            assert metadata['status'] != 'ok', metadata
            return
        assert metadata['status'] == 'ok', metadata
        assert metadata['identity_proven'] and metadata['candidate_total_known'] and metadata['signing_gated']
        if mode in ['items-update','accounts-update','lock-update']:
            time.sleep(.5)
            assert private({**request,'operation':'approve','request_handle':metadata.get('request_handle','') ,'candidate':metadata.get('candidates',[{}])[0]})['status'] != 'approved'
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            return
        if mode in ['two','hidden-two','out-of-order']:
            time.sleep(.6)
            metadata = private(request)
            assert metadata['candidate_count'] == 2, metadata
            assert private({**request,'operation':'approve','request_handle':metadata['request_handle'],'candidate':metadata['candidates'][0]})['status'] != 'approved'
            return
        assert metadata['candidate_count'] == 1
        approve = {**request,'operation':'approve','request_handle':metadata['request_handle'],'candidate':metadata['candidates'][0]}
        # Reconnect only the trusted harness. Lane endpoints remain blocked.
        cdp.close(); cdp = CDP(port)
        attached = cdp.call('Target.attachToTarget', {'targetId':tab,'flatten':True})['result']['sessionId']
        assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
        if mode in ['forged','alternate','settings-mutation','unknown-action']:
            time.sleep(.3)
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            return
        if mode == 'inspect':
            assert private(request)['status'] == 'ok'
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            return
        if mode == 'wrong-owner':
            assert private({**approve,'agent':'another-agent'})['status'] == 'ownership_mismatch'
            return
        if mode == 'wrong-tuple':
            assert private({**approve,'candidate':{**metadata['candidates'][0],'item_id':'other'}})['status'] == 'refused'
            return
        if mode == 'wrong-handle':
            assert private({**approve,'request_handle':'other'})['status'] == 'refused'
            return
        if mode == 'worker-stop':
            targets = cdp.call('Target.getTargets')['result']['targetInfos']
            worker = next(t for t in targets if t.get('type') == 'service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
            cdp.call('Target.closeTarget', {'targetId':worker['targetId']})
            time.sleep(.3)
            assert private(approve)['status'] != 'approved'
            return
        if mode == 'prompt-navigation':
            cdp.evaluate(attached, 'document.getElementById("native-prototype-fixture").src="about:blank"')
            time.sleep(.2)
            assert private(approve)['status'] != 'approved'
            return
        if mode == 'expired-action':
            assert private(approve)['status'] != 'approved'
            time.sleep(1)
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
            return
        if mode == 'lane-control':
            lane = connect(f'ws://127.0.0.1:{port}/devtools/session/{session}',open_timeout=8)
            try:
                lane.send(json.dumps({'id':1,'method':'Debugger.enable'}))
                try:
                    response = json.loads(lane.recv(timeout=.5))
                    assert 'result' not in response
                except TimeoutError: pass
            finally: lane.close()
            return
        if mode == 'navigation':
            cdp.call('Page.navigate', {'url':'https://www.webauthn.me/?changed'}, attached)
            assert private(approve)['status'] != 'approved'
            return
        if mode == 'cancel':
            private({**request,'operation':'cancel'})
            assert private(approve)['status'] != 'approved'
            return
        if mode == 'overlap':
            cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:"one"},"*")')
            time.sleep(.2)
            assert private(approve)['status'] != 'approved'
            return
        if mode in ['broker','broker-wrong-id']:
            assert a.vaultwirectl
            grants = profile/'test-grants.toml'
            grants.write_text("[[grant]]\nlane='native-passkey-test'\nshuttle_agent='native-passkey-test'\naccount='fake'\nvaults=['Agent logins']\n[[grant.rule]]\nitem='fixture-item'\nallow_native_passkey=true\nnative_passkey_origins=['https://www.webauthn.me']\n")
            items = profile/'test-items.json'
            items.write_text(json.dumps([{'id':'fixture-item','title':'Native prototype test','vault':{'id':'fakevault','name':'Agent logins'},'urls':[{'href':'https://www.webauthn.me'}],'fields':[{'purpose':'USERNAME','value':'native-prototype-user'}]}]))
            env = os.environ.copy()
            env.update(VAULTWIRE_NATIVE_FD=str(parent.fileno()),VAULTWIRE_GRANTS=str(grants),VAULTWIRE_AUDIT_DIR=str(profile/'audit'),VAULTWIRE_FAKE_ITEMS=str(items))
            command = [str(a.vaultwirectl.resolve()),'browser','passkey-login','--native','--lane','native-passkey-test','--item','native_prototype_test','--session',session,'--target',tab]
            inspected = subprocess.run(command, env=env, pass_fds=(parent.fileno(),), capture_output=True, text=True, timeout=20)
            assert inspected.returncode == 0 and json.loads(inspected.stdout)['outcome'] == ('refused' if mode == 'broker-wrong-id' else 'inspect_allowed'), inspected.stdout+inspected.stderr
            result = subprocess.run(command+['--inspect-only=false'], env=env, pass_fds=(parent.fileno(),), capture_output=True, text=True, timeout=20)
            if mode == 'broker-wrong-id':
                assert result.returncode == 0 and json.loads(result.stdout)['reason'] == 'candidate_identity_mismatch', result.stdout+result.stderr
                assert private({'operation':'status'})['signing_permit_consumed'] is False
                assert 'approval_authorized' not in (profile/'audit/audit.jsonl').read_text()
                return
            assert result.returncode == 0 and json.loads(result.stdout)['outcome'] == 'approved', result.stdout+result.stderr
            audit = (profile/'audit/audit.jsonl').read_text()
            assert 'native-prototype-user' not in result.stdout+audit
        else:
            if mode == 'concurrent':
                parent.send(json.dumps(approve).encode()); parent.send(json.dumps(approve).encode())
                replies = [json.loads(parent.recv(65536)) for _ in range(2)]
                assert sum(r['status'] == 'approved' for r in replies) == 1, replies
            else:
                result = private(approve)
                assert result['status'] == 'approved', result
            if mode == 'replay': assert private(approve)['status'] != 'approved'
        if mode == 'disconnect-signing':
            parent.close()
            time.sleep(.6)
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
            return
        if mode == 'expired-signing':
            time.sleep(11)
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
            return
        if mode == 'wrong-signing-route':
            time.sleep(.3)
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
            return
        for _ in range(50):
            if private({'operation':'status'})['signing_permit_consumed']: break
            time.sleep(.1)
        assert private({'operation':'status'})['signing_permit_consumed'], 'pre-signing guard did not consume authorization'
        for _ in range(30):
            if cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') == '1': break
            time.sleep(.1)
        assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') == '1', 'action never crossed guarded synthetic signing boundary'
        if mode == 'post-selection-refresh':
            for _ in range(30):
                if cdp.evaluate(attached, 'document.documentElement.dataset.fixtureRefreshed') == '1': break
                time.sleep(.1)
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureRefreshed') == '1', 'stock presentation refresh was denied'
            assert private(request)['status'] != 'ok'
            assert private(approve)['status'] != 'approved'

    finally:
        if cdp:
            try: cdp.close()
            except Exception: pass
        browser.terminate()
        try: browser.wait(timeout=10)
        except subprocess.TimeoutExpired: browser.kill(); browser.wait(timeout=10)
        parent.close(); log.close()

results = []
for mode in a.case or ['inspect','approve','broker','replay','concurrent','forged','alternate','settings-mutation','unknown-action','two','hidden-two','missing-id','wrong-id','conditional-entry','autofill','pending','fill-state','error','auto-sign','conditional','wrong-owner','wrong-tuple','wrong-handle','navigation','cancel','overlap','version','structured','bad-pin','wrong-signing-route','double-sign','legacy-sign','expired-action','worker-stop','prompt-navigation','lane-control','broker-wrong-id','out-of-order','items-update','accounts-update','lock-update','null-result','malformed-row','expired-signing','disconnect-signing','filtered-request','post-selection-refresh']:
    try:
        check(mode); results.append({'case':mode,'ok':True}); print('PASS', mode, flush=True)
    except Exception as e:
        import traceback
        traceback.print_exc()
        results.append({'case':mode,'ok':False,'error':str(e)}); print('FAIL', mode, str(e), flush=True)
(a.output/'results.json').write_text(json.dumps(results, indent=2)+'\n')
raise SystemExit(0 if all(r['ok'] for r in results) else 1)
