#!/usr/bin/env python3
"""Isolated USO metadata/action and pre-signing gate tests, without credentials."""
import argparse, base64, json, os, shutil, socket, subprocess, tempfile, time, urllib.request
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
        call_id = self.sequence
        packet = {'id':call_id,'method':method,'params':params or {}}
        if session:
            packet['sessionId'] = session
        self.ws.send(json.dumps(packet))
        while True:
            result = json.loads(self.ws.recv(timeout=8))
            if result.get('method') == 'Fetch.requestPaused':
                self.sequence += 1
                self.ws.send(json.dumps({'id':self.sequence, 'sessionId':result['sessionId'],
                    'method':'Fetch.fulfillRequest', 'params':{
                        'requestId':result['params']['requestId'], 'responseCode':200,
                        'responseHeaders':[{'name':'Content-Type','value':'text/html'}],
                        'body':base64.b64encode(b'<!doctype html><title>Synthetic account bridge</title><body>Credential-free fixture</body>').decode()}}))
            if result.get('id') == call_id:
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
    if mode in ['version','structured','bad-pin'] or mode.startswith('toolbar-'):
        fixture = profile/'extension'
        shutil.copytree(a.fixture, fixture)
        manifest = json.loads((fixture/'manifest.json').read_text())
        if mode == 'version': manifest['version'] = '99.0'
        if mode == 'structured': manifest['message_serialization'] = 'structured_clone'
        if mode.startswith('toolbar-'): manifest['action'] = {'default_popup':'popup/index.html'}
        (fixture/'manifest.json').write_text(json.dumps(manifest))
        if mode.startswith('toolbar-input'):
            field = ' value="synthetic-existing"' if mode == 'toolbar-input-nonempty' else ''
            if mode == 'toolbar-input-disabled': field += ' disabled'
            (fixture/'popup/index.html').write_text('<!doctype html><form><input type="password"'+field+'><button>Submit</button></form><script src="index.js" defer></script>')
            (fixture/'popup/index.js').write_text("document.querySelector('input').addEventListener('keydown',event=>{event.preventDefault();document.documentElement.dataset.enterKey=String(event.key==='Enter');document.documentElement.dataset.composing=String(event.isComposing);document.documentElement.dataset.trusted=String(event.isTrusted);if(event.key==='Enter'&&!event.isComposing)document.querySelector('form').requestSubmit();});document.querySelector('form').addEventListener('submit',event=>{event.preventDefault();document.documentElement.dataset.submits=String(1+Number(document.documentElement.dataset.submits||0));document.documentElement.dataset.dummyMatched=String(document.querySelector('input').value==='shuttle-input-check-not-a-password');});")
        if mode == 'bad-pin':
            with (fixture/'background/background.js').open('a') as f: f.write('\n// unreviewed\n')
    log = (profile/'browser.log').open('wb')
    browser = subprocess.Popen([str(a.browser.resolve()), '--ozone-platform=headless' if mode.startswith('toolbar-') else '--headless=new', '--user-data-dir='+str(profile), '--remote-debugging-address=127.0.0.1', '--remote-debugging-port=0', '--load-extension='+str(fixture.resolve()), '--shuttle-native-passkey-fd='+str(child.fileno()), '--shuttle-native-passkey-fixture', '--no-first-run', '--no-default-browser-check'], pass_fds=(child.fileno(),), stdout=log, stderr=log)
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
        toolbar_request = {**request, 'operation':'toolbar', 'action':'status'}
        if mode == 'toolbar-no-prepare':
            for action in ['status','focus-popup','test-password-input']:
                assert private({**toolbar_request,'action':action})['status'] == 'not_ready'
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        prepare = {**request, 'operation':'prepare'}
        if mode != 'account-no-prepare':
            if mode == 'prepare-scope':
                for change in [{'agent':'another-agent'}, {'session':'another-session'}]:
                    assert private({**prepare, **change})['status'] == 'ownership_mismatch'
                    assert not private({'operation':'status'})['preparation_bound']
            assert private(prepare)['status'] == 'preparing'
            assert private(prepare)['status'] == 'not_ready'
        if mode.startswith('toolbar-'):
            cdp.call('Page.bringToFront', {}, attached)
            for change in [{'agent':'another-agent'},{'session':'another-session'}]:
                assert private({**toolbar_request,**change})['status'] == 'ownership_mismatch'
            assert private({**toolbar_request,'action':'click-onepassword'})['status'] == 'menu_not_open'
            if mode == 'toolbar-inactive':
                other_session=mcp(port,'open-session',{'agent':'native-passkey-test'})['sessionId']
                other=mcp(port,'allocate-tab',{'sessionId':other_session,'url':'about:blank'})['targetId']
                cdp.call('Target.activateTarget',{'targetId':other})
                assert private(toolbar_request)['status']=='inactive_target'
                assert private({**toolbar_request,'action':'open-menu','agent':'other'})['status']=='ownership_mismatch'
                assert private(toolbar_request)['status']=='inactive_target'
            opened = private({**toolbar_request,'action':'open-menu'})
            assert opened['status'] == 'toolbar_checked' and opened['menu_visible'], opened
            assert opened['menu_button_enabled'] and opened['menu_button_visible'], opened
            clicked = private({**toolbar_request,'action':'click-onepassword'})
            assert clicked['status'] == 'toolbar_checked', clicked
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                state = private(toolbar_request)
                if state.get('popup_visible') and state.get('popup_loaded'): break
                time.sleep(.1)
            assert state.get('popup_visible') and state.get('popup_loaded'), state
            assert state['action_runner_present'] and state['action_has_popup'], state
            assert not private({'operation':'status'})['signing_permit_consumed']
            if mode.startswith('toolbar-input'):
                assert private({**toolbar_request,'action':'focus-popup'})['status'] == 'toolbar_checked'
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    state = private(toolbar_request)
                    if state.get('popup_focus_state') != 'pending' and (
                            state.get('popup_focus_state') != 'focused_empty' or state.get('password_input_focused')): break
                    time.sleep(.1)
                if mode == 'toolbar-input-nonempty':
                    assert state['popup_focus_state'] == 'field_not_empty', state
                    assert private({**toolbar_request,'action':'test-password-input'})['status'] == 'password_input_not_ready'
                elif mode == 'toolbar-input-disabled':
                    assert state['popup_focus_state'] == 'field_disabled', state
                    assert private({**toolbar_request,'action':'test-password-input'})['status'] == 'password_input_not_ready'
                else:
                    assert state['popup_active'] and state['password_input_focused'], state
                    assert state['popup_content_focused'] and state['popup_view_focused'], state
                    assert state['popup_focus_state'] == 'focused_empty', state
                    assert private({**toolbar_request,'action':'test-password-input'})['status'] == 'toolbar_checked'
                    deadline = time.monotonic() + 5
                    while time.monotonic() < deadline:
                        state = private(toolbar_request)
                        if state.get('popup_input_state') != 'inserting_dummy': break
                        time.sleep(.1)
                    assert state['popup_input_state'] == 'dummy_verified_enter_dispatched', state
                    assert private({**toolbar_request,'action':'test-password-input'})['status'] == 'input_test_already_used'
                popup = next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                    if t.get('url','').startswith('chrome-extension://'+EXT+'/popup/index.html'))
                popup_session = cdp.call('Target.attachToTarget', {'targetId':popup['targetId'],'flatten':True})['result']['sessionId']
                if mode == 'toolbar-input':
                    for _ in range(30):
                        if cdp.evaluate(popup_session, 'document.documentElement.dataset.submits') == '1': break
                        time.sleep(.1)
                    assert cdp.evaluate(popup_session, 'document.documentElement.dataset.submits') == '1'
                    assert cdp.evaluate(popup_session, 'document.documentElement.dataset.dummyMatched') == 'true'
                    assert cdp.evaluate(popup_session, 'document.documentElement.dataset.enterKey') == 'true'
                    assert cdp.evaluate(popup_session, 'document.documentElement.dataset.composing') == 'false'
                    assert cdp.evaluate(popup_session, 'document.documentElement.dataset.trusted') == 'true'
                else:
                    assert cdp.evaluate(popup_session, 'document.documentElement.dataset.submits') is None
                    if mode == 'toolbar-input-nonempty':
                        assert cdp.evaluate(popup_session, "document.querySelector('input').value==='synthetic-existing'") is True
            if mode == 'toolbar-after-arm':
                assert private({**request,'operation':'arm','origin':'https://www.webauthn.me'})['status'] == 'armed'
                for action in ['status','focus-popup','test-password-input']:
                    assert private({**toolbar_request,'action':action})['status'] == 'not_ready'
            return
        if mode.startswith('registration-'):
            arm = {**request,'operation':'arm','origin':'https://www.webauthn.me'}
            verification = {**request,'operation':'registration','action':'prepare',
                            'account':'FAKEACCOUNT','vault':'fakevault'}
            control = {**request,'operation':'registration','action':'status'}
            if mode == 'registration-wrong-origin':
                cdp.call('Page.navigate',{'url':'https://example.com/'},attached)
                time.sleep(.2)
                assert private(verification)['status']=='origin_mismatch'
                return
            if mode == 'registration-wrong-owner':
                assert private({**verification,'agent':'other'})['status']=='ownership_mismatch'
                return
            if mode == 'registration-after-arm':
                assert private(arm)['status']=='armed'
                assert private(verification)['status']=='not_ready'
                return
            targets=cdp.call('Target.getTargets')['result']['targetInfos']
            worker=next(t for t in targets if t.get('type')=='service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
            worker_session=cdp.call('Target.attachToTarget',{'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
            cdp.evaluate(worker_session,"globalThis.registrationSaves=0;globalThis.registrationSeen=false;chrome.runtime.onMessage.addListener((message,sender,reply)=>{if(message.name==='create-credential'){globalThis.registrationSeen=true;globalThis.registrationReply=reply;return true;}});chrome.runtime.onConnect.addListener(port=>{if(!port.name.startsWith('passkey-save-prompt/'))return;port.postMessage({type:'new-passkey-data',data:{defaultSuggestedVaultId:{accountUuid:'FAKEACCOUNT',vaultUuid:'fakevault'}}});port.onMessage.addListener(message=>{if(message.type==='new-passkey-save'||message.type==='update-passkey-save'){globalThis.registrationSaves++;globalThis.registrationReply({type:'Success',data:{type:'create-credential-success'}});port.postMessage({type:'passkey-register-success',data:{}});}});});")
            if mode != 'registration-no-prepare':
                assert private(verification)['status']=='registration_prepared'
                assert private(verification)['status']=='registration_refused'
            if mode in ['registration-background-reply','registration-background-after-arm']:
                if mode == 'registration-background-after-arm':assert private(arm)['status']=='armed'
                cdp.evaluate(worker_session, "globalThis.boundReply=false;chrome.tabs.query({},tabs=>{const t=tabs.find(x=>x.url==='https://www.webauthn.me/');chrome.tabs.sendMessage(t.id,{name:'fixture-prompt-id'},r=>{void chrome.runtime.lastError;globalThis.boundReply=r==='synthetic-request-id';});})")
                for _ in range(30):
                    if cdp.evaluate(worker_session,'globalThis.boundReply') is True:break
                    time.sleep(.1)
                assert cdp.evaluate(worker_session,'globalThis.boundReply') is (mode=='registration-background-reply')
                assert not private({'operation':'status'})['signing_permit_consumed']
                return
            cdp.evaluate(attached,'window.postMessage('+json.dumps({'fixtureRegistration':True,'wrongRP':mode=='registration-wrong-rp'})+',"*")')
            for _ in range(30):
                if cdp.evaluate(worker_session,'globalThis.registrationSeen') is True:break
                time.sleep(.1)
            if mode in ['registration-no-prepare','registration-wrong-rp']:
                assert cdp.evaluate(worker_session,'globalThis.registrationSeen') is False
                assert not private({'operation':'status'})['signing_permit_consumed']
                return
            assert cdp.evaluate(worker_session,'globalThis.registrationSeen') is True
            if mode == 'registration-incomplete':
                assert private(arm)['status']=='registration_incomplete'
                return
            cdp.evaluate(attached,"(()=>{const e=document.createElement('iframe');e.src='chrome-extension://"+EXT+"/inline/notification/notification.html?mode="+mode+"';document.body.appendChild(e)})()")
            for _ in range(40):
                if private(control).get('default_vault_matches'):break
                time.sleep(.1)
            assert private(control)['default_vault_matches'] is True
            assert private({**control,'action':'save','script':'true'})['status']=='registration_refused'
            assert private({**control,'action':'save'})['status']=='registration_ui_pending'
            for _ in range(30):
                state=private(control)
                if state.get('completed') or mode in ['registration-wrong-vault','registration-wrong-account','registration-update']:
                    time.sleep(.2);break
                time.sleep(.1)
            state=private(control)
            if mode in ['registration-wrong-vault','registration-wrong-account','registration-update']:
                assert not state['saved'] and not state['completed'],state
                assert cdp.evaluate(worker_session,'globalThis.registrationSaves')==0
            else:
                assert state['saved'] and state['completed'],state
                assert cdp.evaluate(worker_session,'globalThis.registrationSaves')==1
                assert private({**control,'action':'save'})['status']=='registration_ui_unavailable'
                assert private(arm)['status']=='armed'
                assert private(control)['status']=='not_ready'
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        account_session = None
        if mode.startswith('account-'):
            owner = session
            if mode == 'account-other-session':
                owner = mcp(port, 'open-session', {'agent':'native-passkey-test'})['sessionId']
            if mode.startswith('account-extension-'):
                worker = next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                    if t.get('type') == 'service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
                worker_session = cdp.call('Target.attachToTarget', {'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
                cdp.call('Page.bringToFront', {}, attached)
                if mode == 'account-extension-wrong-parent':
                    parent_tab = cdp.call('Target.createTarget', {'url':'about:blank','newWindow':True})['result']['targetId']
                    parent_session = cdp.call('Target.attachToTarget', {'targetId':parent_tab,'flatten':True})['result']['sessionId']
                    cdp.call('Page.bringToFront', {}, parent_session)
                before = {t['targetId'] for t in cdp.call('Target.getTargets')['result']['targetInfos']}
                cdp.evaluate(worker_session, "chrome.tabs.create({url:'about:blank',active:false,index:0})")
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    added = [t for t in cdp.call('Target.getTargets')['result']['targetInfos'] if t['targetId'] not in before and t.get('type')=='page']
                    if added: break
                    time.sleep(.1)
                assert len(added)==1, added
                account = added[0]['targetId']
            elif mode.startswith('account-human-'):
                account = cdp.call('Target.createTarget', {'url':'about:blank','newWindow':True})['result']['targetId']
            else:
                account = mcp(port, 'allocate-tab', {'sessionId':owner, 'url':'about:blank'})['targetId']
            account_session = cdp.call('Target.attachToTarget', {'targetId':account,'flatten':True})['result']['sessionId']
            if mode.startswith(('account-extension-','account-human-')):
                leased = {t['targetId'] for s in mcp(port,'list-sessions',{})['sessions'] for t in s['tabs']}
                assert account not in leased, 'fixture account tab must be human-owned'
            cdp.call('Fetch.enable', {'patterns':[{'resourceType':'Document','requestStage':'Request'}]}, account_session)
            origin = 'https://example.com' if mode in ['account-wrong-origin','account-human-wrong-origin'] else 'https://account.1password.com'
            cdp.call('Page.navigate', {'url':origin+'/'}, account_session)
            for _ in range(80):
                if cdp.evaluate(account_session, 'document.documentElement.dataset.fixtureContentReady') == '1': break
                time.sleep(.1)
            assert cdp.evaluate(account_session, 'document.documentElement.dataset.fixtureContentReady') == '1'
            worker = next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                if t.get('type') == 'service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
            worker_session = cdp.call('Target.attachToTarget', {'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
            cdp.evaluate(worker_session, "chrome.runtime.onMessage.addListener((message, sender, reply) => { if (['sign-in-succeeded','b5x-request-session-init','b5x-credential-hydration'].includes(message.name)) { globalThis.accountRequestSeen = true; if (message.data?.delayed) { globalThis.accountDelayedReply = reply; return true; } reply({type:'Success', data:{complete:true}}); } })")

            def account_message(operation, expected, delayed=False):
                cdp.evaluate(account_session, 'window.postMessage('+json.dumps({'fixtureAccountOperation':operation,'delayed':delayed})+',"*")')
                for _ in range(25):
                    value = cdp.evaluate(account_session, 'document.documentElement.dataset.fixtureAccountReply')
                    if value != 'waiting': break
                    time.sleep(.05)
                value = cdp.evaluate(account_session, 'document.documentElement.dataset.fixtureAccountReply')
                assert (value == '1') == expected, (operation, value, expected)

            recovery = {**request,'operation':'account','action':'bind'}
            if mode in ['account-extension-wrong-parent','account-human-wrong-origin']:
                account_message('sign-in-succeeded', False)
                if mode == 'account-human-wrong-origin':
                    assert private(recovery)['status']=='account_tab_unavailable'
                return
            if mode.startswith('account-human-'):
                account_message('sign-in-succeeded', False)
                for change in [{'agent':'another-agent'},{'session':'another-session'}]:
                    assert private({**recovery,**change})['status']=='ownership_mismatch'
                assert private(recovery)['status']=='account_bound'
                assert private({**recovery,'action':'status'})['recovery_bound']
                if mode == 'account-human-reload':
                    assert private({**recovery,'action':'reload'})['status']=='account_reload_requested'
                    for _ in range(50):
                        if cdp.evaluate(account_session, 'document.documentElement.dataset.fixtureContentReady')=='1': break
                        time.sleep(.1)
                    account_message('sign-in-succeeded', True)
                    return
            if mode in ['account-no-prepare','account-other-session','account-wrong-origin']:
                account_message('sign-in-succeeded', False)
                assert not private({'operation':'status'})['signing_permit_consumed']
                if mode == 'account-no-prepare':
                    assert private({**request,'operation':'arm','origin':'https://www.webauthn.me'})['status'] == 'not_ready'
                    assert private(recovery)['status']=='not_ready'
                if mode == 'account-other-session':
                    assert private(recovery)['status']=='account_tab_unavailable'
                return
            for operation in ['sign-in-succeeded','b5x-request-session-init','b5x-credential-hydration']:
                account_message(operation, True)
            if mode in ['account-setup','account-extension-created','account-human-bind']:
                state = private({'operation':'status'})
                assert state['preparation_bound'] and not state['request_armed'] and not state['ceremony_started'] and not state['signing_permit_consumed'], state
                return
            if mode in ['account-background-reply', 'account-background-after-arm']:
                # A worker-initiated configuration query receives a content-script reply.
                cdp.evaluate(worker_session, "globalThis.accountUiReply = false; chrome.tabs.query({}, tabs => { const tab = tabs.find(t => t.url === 'https://account.1password.com/'); chrome.tabs.sendMessage(tab.id, {name:'fixture-account-configuration'}, response => { void chrome.runtime.lastError; globalThis.accountUiReply = response?.data?.complete === true; }); })")
                for _ in range(30):
                    if cdp.evaluate(worker_session, 'globalThis.accountUiReply') is True: break
                    time.sleep(.1)
                assert cdp.evaluate(worker_session, 'globalThis.accountUiReply') is True
                if mode == 'account-background-reply': return
            if mode == 'account-delayed-reply':
                account_message('sign-in-succeeded', False, delayed=True)
                assert cdp.evaluate(worker_session, 'typeof globalThis.accountDelayedReply') == 'function'
        popup_session = None
        if mode in ['popup-setup', 'popup-setup-after-request', 'popup-background-reply', 'setup-authentication',
                    'signed-in-popup-setup','signed-in-popup-after-arm','signed-in-popup-delayed-reply']:
            popup = mcp(port, 'allocate-tab', {'sessionId':session,
                'url':'chrome-extension://'+EXT+'/popup/index.html'})['targetId']
            popup_session = cdp.call('Target.attachToTarget',
                {'targetId':popup,'flatten':True})['result']['sessionId']
            time.sleep(.2)
            cdp.evaluate(popup_session, "window.setupReply = false; chrome.runtime.sendMessage({name:'get-settings-configuration'}, response => { void chrome.runtime.lastError; window.setupReply = response?.type === 'Success'; })")
            for _ in range(30):
                if cdp.evaluate(popup_session, 'window.setupReply') is True: break
                time.sleep(.1)
            assert cdp.evaluate(popup_session, 'window.setupReply') is True, 'popup setup message was blocked'
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            if mode.startswith('signed-in-popup-'):
                worker = next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                    if t.get('type') == 'service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
                worker_session = cdp.call('Target.attachToTarget',
                    {'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
                operations = ['get-core-item-details','ssh-onboarding-config','get-trusted-device-enrollments',
                    'handle-is-active-account-guest','handle-is-active-account-business',
                    'prompt-migration-enforcement-for-popup','remove-security-review-notification']
                cdp.evaluate(worker_session, "chrome.runtime.onMessage.addListener((message, sender, reply) => { if ("+json.dumps(operations)+".includes(message.name)) { if (message.data?.delayed) { globalThis.popupDelayedReply = reply; return true; } reply({type:'Success',data:{complete:true}}); } })")

                def popup_message(operation, expected, delayed=False):
                    cdp.evaluate(popup_session, "window.signedInReply = false; chrome.runtime.sendMessage({name:"+json.dumps(operation)+",data:{delayed:"+json.dumps(delayed)+"}}, response => { void chrome.runtime.lastError; window.signedInReply = response?.data?.complete === true; })")
                    for _ in range(20):
                        if cdp.evaluate(popup_session, 'window.signedInReply') is True: break
                        time.sleep(.05)
                    assert cdp.evaluate(popup_session, 'window.signedInReply') is expected, operation

                for operation in operations: popup_message(operation, True)
                if mode == 'signed-in-popup-setup': return
                if mode == 'signed-in-popup-delayed-reply':
                    popup_message('get-core-item-details', False, delayed=True)
                    assert cdp.evaluate(worker_session, 'typeof globalThis.popupDelayedReply') == 'function'
            if mode == 'popup-setup': return
            if mode == 'popup-background-reply':
                cdp.evaluate(popup_session, "chrome.runtime.onMessage.addListener((message, sender, reply) => { if (message.name === 'fixture-ui-configuration') reply({type:'Success', data:{ready:true}}); })")
                worker = next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                    if t.get('type') == 'service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
                worker_session = cdp.call('Target.attachToTarget',
                    {'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
                cdp.evaluate(worker_session, "globalThis.uiReply = false; chrome.runtime.sendMessage({name:'fixture-ui-configuration'}, response => { void chrome.runtime.lastError; globalThis.uiReply = response?.type === 'Success' && response?.data?.ready === true; })")
                for _ in range(30):
                    if cdp.evaluate(worker_session, 'globalThis.uiReply') is True: break
                    time.sleep(.1)
                assert cdp.evaluate(worker_session, 'globalThis.uiReply') is True, 'popup response to background was blocked'
                assert private({'operation':'status'})['signing_permit_consumed'] is False
                return
            if mode == 'setup-authentication':
                worker = next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                    if t.get('type') == 'service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
                worker_session = cdp.call('Target.attachToTarget',
                    {'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
                cdp.evaluate(worker_session, "chrome.runtime.onMessage.addListener((message, sender, reply) => { if (message.name === 'authorize-browser') reply({type:'Success', data:{complete:true}}); })")
                cdp.evaluate(popup_session, "window.authReply = false; chrome.runtime.sendMessage({name:'authorize-browser', data:{proof:'synthetic'}}, response => { void chrome.runtime.lastError; window.authReply = response?.data?.complete === true; })")
                for _ in range(30):
                    if cdp.evaluate(popup_session, 'window.authReply') is True: break
                    time.sleep(.1)
                assert cdp.evaluate(popup_session, 'window.authReply') is True, 'setup authentication completion was blocked'
        arm = {**request, 'operation':'arm', 'origin':'https://www.webauthn.me'}
        if mode == 'preparation-request':
            cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:"auto-sign"},"*")')
            cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:"one"},"*")')
            cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:"conditional"},"*")')
            time.sleep(.3)
            state = private({'operation':'status'})
            assert state['status'] == 'ready', state
            assert not state['ceremony_started'] and not state['request_armed'], state
            assert state['preparation_request_blocked'] and not state['signing_permit_consumed'], state
            mcp(port, 'allocate-tab', {'sessionId':session,'url':'about:blank'})
        if mode == 'arm-scope':
            for change, expected in [({'agent':'another-agent'},'ownership_mismatch'),
                                     ({'session':'another-session'},'ownership_mismatch'),
                                     ({'origin':'https://example.com'},'origin_mismatch')]:
                assert private({**arm, **change})['status'] == expected
                assert not private({'operation':'status'})['request_armed']
        assert private(arm)['status'] == 'armed'
        if mode in ['signed-in-popup-after-arm','signed-in-popup-delayed-reply']:
            if mode == 'signed-in-popup-delayed-reply':
                cdp.evaluate(worker_session, "globalThis.popupDelayedReply({type:'Success',data:{complete:true}})")
                time.sleep(.3)
                assert cdp.evaluate(popup_session, 'window.signedInReply') is False
            else:
                for operation in operations: popup_message(operation, False)
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        if mode == 'prepare-scope': return
        if mode in ['account-after-arm', 'account-delayed-reply', 'account-background-after-arm',
                    'account-extension-after-arm','account-human-after-arm']:
            if mode == 'account-delayed-reply':
                cdp.evaluate(worker_session, "globalThis.accountDelayedReply({type:'Success',data:{complete:true}})")
                time.sleep(.3)
                assert cdp.evaluate(account_session, 'document.documentElement.dataset.fixtureAccountReply') != '1'
            elif mode == 'account-background-after-arm':
                cdp.evaluate(worker_session, "globalThis.accountUiReply = false; chrome.tabs.query({}, tabs => { const tab = tabs.find(t => t.url === 'https://account.1password.com/'); chrome.tabs.sendMessage(tab.id, {name:'fixture-account-configuration'}, response => { void chrome.runtime.lastError; globalThis.accountUiReply = response?.data?.complete === true; }); })")
                time.sleep(.3)
                assert cdp.evaluate(worker_session, 'globalThis.accountUiReply') is False
            else:
                account_message('sign-in-succeeded', False)
            if mode == 'account-human-after-arm':
                assert private(recovery)['status']=='not_ready'
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        if mode == 'arm-scope':
            assert private(arm)['status'] == 'not_ready'
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        if mode == 'other-tab-after-arm':
            other = mcp(port, 'allocate-tab', {'sessionId':session,'url':'about:blank'})['targetId']
            other_session = cdp.call('Target.attachToTarget', {'targetId':other,'flatten':True})['result']['sessionId']
            cdp.call('Page.navigate', {'url':'https://www.webauthn.me/'}, other_session)
            for _ in range(100):
                if cdp.evaluate(other_session, 'document.documentElement.dataset.fixtureContentReady') == '1': break
                time.sleep(.1)
            assert cdp.evaluate(other_session, 'document.documentElement.dataset.fixtureContentReady') == '1'
            cdp.evaluate(other_session, 'window.postMessage({nativePrototypeFixture:"one"},"*")')
            time.sleep(.3)
            state = private({'operation':'status'})
            assert state['request_armed'] and not state['ceremony_started'], state
            assert state['preparation_request_blocked'] and not state['signing_permit_consumed'], state
            mcp(port, 'allocate-tab', {'sessionId':session,'url':'about:blank'})
        if mode == 'arm-document-navigation':
            cdp.call('Page.navigate', {'url':'https://www.webauthn.me/?new-document'}, attached)
            for _ in range(100):
                if cdp.evaluate(attached, 'document.documentElement.dataset.fixtureContentReady') == '1': break
                time.sleep(.1)
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureContentReady') == '1'
            cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:"one"},"*")')
            time.sleep(.3)
            assert private(request)['status'] != 'ok'
            assert not private({'operation':'status'})['ceremony_started']
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        if mode == 'unsupported-before-supported':
            cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:"conditional"},"*")')
            time.sleep(.3)
            assert not private({'operation':'status'})['ceremony_started']
            mcp(port, 'allocate-tab', {'sessionId':session,'url':'about:blank'})
        fixture_mode = mode if mode in ['two','hidden-two','missing-id','wrong-id','conditional-entry','autofill','pending','fill-state','error','auto-sign','forged','alternate','settings-mutation','unknown-action','conditional','wrong-signing-route','double-sign','legacy-sign','expired-action','out-of-order','items-update','accounts-update','lock-update','null-result','malformed-row','expired-signing','disconnect-signing','filtered-request','post-selection-refresh'] else 'one'
        if mode == 'broker-wrong-id': fixture_mode = 'wrong-id'
        cdp.evaluate(attached, 'window.postMessage({nativePrototypeFixture:'+json.dumps(fixture_mode)+'},"*")')
        metadata = {}
        for _ in range(35):
            metadata = private(request)
            if metadata['status'] == 'ok' or (mode in ['auto-sign','legacy-sign'] and metadata['status'] == 'stock_signing_gate_unavailable'): break
            time.sleep(.1)
        diagnostic = private({'operation':'status'})
        assert not any(k in diagnostic for k in ['candidates','origin','rp_id','request_handle'])
        expected_states = {'inspect':'ready','two':'ready','missing-id':'item_identity_incomplete',
            'conditional-entry':'passkey_entry_invalid','autofill':'no_passkey_entries',
            'pending':'entry_list_unavailable','fill-state':'continuation_state',
            'error':'configuration_not_ok','null-result':'configuration_not_ok',
            'malformed-row':'entry_invalid'}
        if mode in expected_states:
            assert diagnostic['prompt_state'] == expected_states[mode], diagnostic
            assert diagnostic['request_present'] and diagnostic['prompt_bound'], diagnostic
        if mode == 'inspect':
            assert diagnostic['candidate_count'] == 1 and diagnostic['request_supported']
            assert diagnostic['invalidation_site'] == 0, diagnostic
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
            assert private({'operation':'status'})['invalidation_site'] > 0
            return
        if mode in ['two','hidden-two','out-of-order']:
            time.sleep(.6)
            metadata = private(request)
            assert metadata['candidate_count'] == 2, metadata
            assert private({**request,'operation':'approve','request_handle':metadata['request_handle'],'candidate':metadata['candidates'][0]})['status'] != 'approved'
            return
        assert metadata['candidate_count'] == 1
        if mode == 'verify-before-approval':
            assert private({**request,'operation':'verify'})['status'] == 'verification_unavailable'
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        if mode == 'account-after-request':
            account_message('sign-in-succeeded', False)
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        approve = {**request,'operation':'approve','request_handle':metadata['request_handle'],'candidate':metadata['candidates'][0]}
        # Reconnect only the trusted harness. Lane endpoints remain blocked.
        cdp.close(); cdp = CDP(port)
        attached = cdp.call('Target.attachToTarget', {'targetId':tab,'flatten':True})['result']['sessionId']
        assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
        if mode == 'prompt-background-reply':
            worker=next(t for t in cdp.call('Target.getTargets')['result']['targetInfos']
                if t.get('type')=='service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
            worker_session=cdp.call('Target.attachToTarget',{'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
            cdp.evaluate(worker_session,"globalThis.boundReply=false;chrome.tabs.query({},tabs=>{const t=tabs.find(x=>x.url==='https://www.webauthn.me/');chrome.tabs.sendMessage(t.id,{name:'fixture-prompt-id'},r=>{void chrome.runtime.lastError;globalThis.boundReply=r==='synthetic-request-id';});})")
            for _ in range(30):
                if cdp.evaluate(worker_session,'globalThis.boundReply') is True:break
                time.sleep(.1)
            assert cdp.evaluate(worker_session,'globalThis.boundReply') is True
            assert not private({'operation':'status'})['signing_permit_consumed']
            return
        if mode in ['popup-setup-after-request', 'setup-authentication']:
            popup_session = cdp.call('Target.attachToTarget',
                {'targetId':popup,'flatten':True})['result']['sessionId']
            operation = 'authorize-browser' if mode == 'setup-authentication' else 'get-settings-configuration'
            cdp.evaluate(popup_session, "window.setupReply = false; chrome.runtime.sendMessage({name:"+json.dumps(operation)+"}, response => { void chrome.runtime.lastError; window.setupReply = response?.type === 'Success'; })")
            time.sleep(.4)
            assert cdp.evaluate(popup_session, 'window.setupReply') is False, 'popup setup remained available during the request'
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            return
        if mode in ['forged','alternate','settings-mutation','unknown-action']:
            time.sleep(.3)
            assert cdp.evaluate(attached, 'document.documentElement.dataset.fixtureSelected') is None
            assert private({'operation':'status'})['signing_permit_consumed'] is False
            return
        if mode in ['inspect','preparation-request','other-tab-after-arm','unsupported-before-supported']:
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
        if mode.startswith('verify-'):
            verification = {**request,'operation':'verify'}
            if mode == 'verify-no-server':
                checked = private(verification)
                assert checked['status'] == 'verification_incomplete' and not checked['test_server_verified'], checked
            elif mode == 'verify-wrong-owner':
                assert private({**verification,'agent':'other'})['status'] == 'verification_unavailable'
                assert private({**verification,'script':'true'})['status'] == 'verification_unavailable'
            elif mode == 'verify-navigation':
                cdp.call('Page.navigate', {'url':'about:blank'}, attached)
                time.sleep(.2)
                assert private(verification)['status'] == 'verification_unavailable'
            else:
                cdp.evaluate(attached, "document.documentElement.dataset.nativeTrial='verified'")
                checked = private(verification)
                assert checked['status'] == 'verified' and checked['test_server_verified'] and checked['signing_permit_consumed'], checked
            return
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
for mode in a.case or ['registration-background-reply','registration-background-after-arm','prompt-background-reply','registration-success','registration-no-prepare','registration-wrong-owner','registration-wrong-origin','registration-after-arm','registration-wrong-vault','registration-wrong-account','registration-update','registration-replay','registration-incomplete','registration-wrong-rp','verify-success','verify-no-server','verify-wrong-owner','verify-navigation','verify-before-approval','account-extension-created','account-extension-wrong-parent','account-extension-after-arm','account-human-bind','account-human-after-arm','account-human-wrong-origin','account-human-reload','toolbar-input','toolbar-input-nonempty','toolbar-input-disabled','toolbar-no-prepare','toolbar-popup','toolbar-inactive','toolbar-after-arm','signed-in-popup-setup','signed-in-popup-after-arm','signed-in-popup-delayed-reply','account-setup','account-no-prepare','account-other-session','account-wrong-origin','account-after-arm','account-after-request','account-delayed-reply','account-background-reply','account-background-after-arm','prepare-scope','popup-setup','popup-setup-after-request','popup-background-reply','preparation-request','arm-scope','other-tab-after-arm','arm-document-navigation','unsupported-before-supported','setup-authentication','inspect','approve','broker','replay','concurrent','forged','alternate','settings-mutation','unknown-action','two','hidden-two','missing-id','wrong-id','conditional-entry','autofill','pending','fill-state','error','auto-sign','conditional','wrong-owner','wrong-tuple','wrong-handle','navigation','cancel','overlap','version','structured','bad-pin','wrong-signing-route','double-sign','legacy-sign','expired-action','worker-stop','prompt-navigation','lane-control','broker-wrong-id','out-of-order','items-update','accounts-update','lock-update','null-result','malformed-row','expired-signing','disconnect-signing','filtered-request','post-selection-refresh']:
    try:
        check(mode); results.append({'case':mode,'ok':True}); print('PASS', mode, flush=True)
    except Exception as e:
        import traceback
        traceback.print_exc()
        results.append({'case':mode,'ok':False,'error':str(e)}); print('FAIL', mode, str(e), flush=True)
(a.output/'results.json').write_text(json.dumps(results, indent=2)+'\n')
raise SystemExit(0 if all(r['ok'] for r in results) else 1)
