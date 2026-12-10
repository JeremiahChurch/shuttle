#!/usr/bin/env python3
"""Exercise real Chromium messaging with a credential-free extension fixture.

Browser-wide CDP here is trusted test infrastructure, on a fresh profile and
an ephemeral loopback port. No installed Shuttle endpoint is contacted.
"""
import argparse,json,os,socket,subprocess,tempfile,time,urllib.request,urllib.error,shutil
from pathlib import Path
from websockets.sync.client import connect

EXT='aeblfdkhhhdcdjpifhhbdiojplfjncoa'
p=argparse.ArgumentParser();p.add_argument('--browser',required=True,type=Path);p.add_argument('--fixture',required=True,type=Path);p.add_argument('--output',required=True,type=Path);p.add_argument('--vaultwirectl',type=Path);p.add_argument('--case',action='append');p.add_argument('--without-native-controller',action='store_true');a=p.parse_args()
if a.without_native_controller and a.case!=['inventory-ui']:p.error('the unprotected baseline supports --case inventory-ui only')
a.output.mkdir(parents=True,exist_ok=True)

def http(port,path,payload=None):
 body=None if payload is None else json.dumps(payload).encode()
 request=urllib.request.Request(f'http://127.0.0.1:{port}{path}',body,{'Content-Type':'application/json'})
 with urllib.request.urlopen(request,timeout=8) as response:return json.load(response)
def mcp(port,name,args):
 r=http(port,'/mcp',{'jsonrpc':'2.0','id':1,'method':'tools/call','params':{'name':name,'arguments':args}})['result']
 if r.get('isError'):raise AssertionError('MCP fixture setup failed')
 return r.get('structuredContent',r)
class CDP:
 def __init__(self,port,session=None):
  self.ws=connect(f'ws://127.0.0.1:{port}/devtools/session/{session}' if session else http(port,'/json/version')['webSocketDebuggerUrl'],open_timeout=8);self.sequence=0
 def call(self,method,params=None,session=None):
  self.sequence+=1;packet={'id':self.sequence,'method':method,'params':params or {}}
  if session:packet['sessionId']=session
  self.ws.send(json.dumps(packet))
  while True:
   response=json.loads(self.ws.recv(timeout=8))
   if response.get('id')==self.sequence:return response
 def evaluate(self,session,expression):return self.call('Runtime.evaluate',{'expression':expression,'returnByValue':True},session).get('result',{}).get('result',{}).get('value')
 def close(self):self.ws.close()

def check(mode):
 profile=Path(tempfile.mkdtemp(prefix='profile-'+mode+'-',dir=a.output))
 (profile/'Default').mkdir()
 (profile/'Default/Preferences').write_text(json.dumps({'shuttle':{'profiles':{'native-passkey-test':{'name':'Synthetic native passkey test','extensions':{EXT:True}}}}}))
 parent,child=socket.socketpair(socket.AF_UNIX,socket.SOCK_SEQPACKET);parent.settimeout(6)
 log=open(profile/'browser.log','wb')
 fixture=a.fixture
 if mode in ['version','structured']:
  fixture=profile/'unknown-extension';shutil.copytree(a.fixture,fixture)
  manifest=json.loads((fixture/'manifest.json').read_text());manifest['version']='99.0' if mode=='version' else '8.12.46.29';
  if mode=='structured':manifest['message_serialization']='structured_clone'
  (fixture/'manifest.json').write_text(json.dumps(manifest))
 command=[str(a.browser.resolve()),'--headless=new','--user-data-dir='+str(profile),'--remote-debugging-address=127.0.0.1','--remote-debugging-port=0','--load-extension='+str(fixture.resolve()),'--shuttle-native-passkey-fd='+str(child.fileno()),'--shuttle-native-passkey-fixture','--no-first-run','--no-default-browser-check']
 if mode=='stock':command=[arg for arg in command if arg!='--shuttle-native-passkey-fixture']
 if a.without_native_controller:command=[arg for arg in command if not arg.startswith('--shuttle-native-passkey-fd=')]
 browser=subprocess.Popen(command,pass_fds=() if a.without_native_controller else (child.fileno(),),stdout=log,stderr=log);child.close();cdp=None;lane_cdp=None
 try:
  for _ in range(150):
   if browser.poll() is not None:raise AssertionError('browser exited')
   active=profile/'DevToolsActivePort'
   if active.exists():break
   time.sleep(.1)
  port=int(active.read_text().splitlines()[0]);assert port!=9333
  session=mcp(port,'open-session',{'agent':'native-passkey-test'})['sessionId']
  if mode=='cdp-created':
   lane_cdp=CDP(port,session)
   tab=lane_cdp.call('Target.createTarget',{'url':'about:blank'})['result']['targetId']
  else:tab=mcp(port,'allocate-tab',{'sessionId':session,'url':'about:blank'})['targetId']
  cdp=CDP(port);attached=cdp.call('Target.attachToTarget',{'targetId':tab,'flatten':True})['result']['sessionId']
  cdp.call('Page.navigate',{'url':'https://www.webauthn.me/'},attached)
  for _ in range(100):
   if cdp.evaluate(attached,'document.readyState')=='complete':break
   time.sleep(.1)
  time.sleep(.5)
  request={'operation':'inspect','agent':'native-passkey-test','session':session,'target':tab}
  def private(req):parent.send(json.dumps(req).encode());return json.loads(parent.recv(65536))
  if mode in ['inventory-ui','inventory-page','channel-capacity']:
   # Trusted fixture setup only: add an inventory responder to the credential-
   # free worker, retaining the exact pinned background file for old-build repro.
   workers=cdp.call('Target.getTargets')['result']['targetInfos']
   worker=next(t for t in workers if t.get('type')=='service_worker' and t.get('url','').startswith('chrome-extension://'+EXT+'/'))
   worker_session=cdp.call('Target.attachToTarget',{'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
   if mode=='channel-capacity':
    cdp.evaluate(worker_session,'self.fixtureHeldPorts=[];chrome.runtime.onConnect.addListener(port=>{self.fixtureHeldPorts.push(port);if(port.name.startsWith("passkey-signin-prompt/"))self.fixturePromptPort=port;})')
   else:
    cdp.evaluate(worker_session,'chrome.runtime.onMessage.addListener((message,sender,reply)=>{if(message.name!=="get-item-list-entries" && message.name!=="fixture-unrelated-large")return false;reply({type:"Success",data:[{title:"Synthetic inventory ".padEnd(300000,"x")}]});return false;})')
  if mode=='inventory-ui':
   ui=cdp.call('Target.createTarget',{'url':'chrome-extension://'+EXT+'/popup/index.html'})['result']['targetId']
   ui_session=cdp.call('Target.attachToTarget',{'targetId':ui,'flatten':True})['result']['sessionId']
   for _ in range(30):
    if cdp.evaluate(ui_session,'window.inventoryCount')==1:break
    time.sleep(.1)
   assert cdp.evaluate(ui_session,'window.inventoryCount')==1,cdp.evaluate(ui_session,'JSON.stringify({inventoryCount:window.inventoryCount,inventoryError:window.inventoryError,ready:document.readyState,title:document.title,path:location.pathname,hasRuntime:!!globalThis.chrome?.runtime,scriptCount:document.scripts.length})')
   time.sleep(.5)
   assert cdp.evaluate(ui_session,'window.unrelatedReceived') is a.without_native_controller,'unrelated large reply did not match the expected protection'
   return
  if mode=='inventory-page':
   cdp.evaluate(attached,'window.postMessage({nativePrototypeInventory:true},"*")')
   time.sleep(1)
   assert cdp.evaluate(attached,'document.documentElement.dataset.fixtureInventory') is None,'page received oversized inventory'
   return
  if mode=='subframe':
   cdp.evaluate(attached,"(()=>{const frame=document.createElement('iframe');frame.src='https://example.com/';document.body.appendChild(frame)})()")
   iframe=None
   for _ in range(70):
    targets=cdp.call('Target.getTargets')['result']['targetInfos']
    iframe=next((t for t in targets if t.get('type')=='iframe' and t.get('url','').startswith('https://example.com')),None)
    if iframe:break
    time.sleep(.1)
   assert iframe,'cross-origin fixture iframe unavailable'
   sub=cdp.call('Target.attachToTarget',{'targetId':iframe['targetId'],'flatten':True})['result']['sessionId']
   time.sleep(.3)
   cdp.evaluate(sub,'window.postMessage({nativePrototypeFixture:"one"},"*")')
   time.sleep(.3)
   assert private(request)['status']=='unsupported_prompt'
   return
  if mode=='extension-navigation':
   lane_cdp=CDP(port,session)
   lane_attached=lane_cdp.call('Target.attachToTarget',{'targetId':tab,'flatten':True})['result']['sessionId']
   for method,params in [('Page.addScriptToEvaluateOnNewDocument',{'source':'window.nativeInjection=true'}),('Runtime.addBinding',{'name':'nativeInjection'})]:
    assert 'error' in lane_cdp.call(method,params,lane_attached)
   try:lane_cdp.call('Page.navigate',{'url':'chrome-extension://'+EXT+'/inline/notification/notification.html'},lane_attached)
   except TimeoutError:pass # responses from the new extension document are intentionally discarded
   assert str(cdp.evaluate(attached,'location.href')).startswith('chrome-extension://'+EXT+'/')
   time.sleep(.5)
   lane_cdp.ws.send(json.dumps({'id':1000,'method':'Runtime.evaluate','sessionId':lane_attached,'params':{'expression':'typeof chrome.runtime'}}))
   try:
    while True:
     reply=json.loads(lane_cdp.ws.recv(timeout=.5))
     if reply.get('id')==1000:assert 'result' not in reply;break
   except TimeoutError:pass
   return
  if mode=='extension-root':
   cdp.evaluate(attached,"(()=>{const frame=document.createElement('iframe');frame.src='chrome-extension://"+EXT+"/inline/notification/notification.html';document.body.appendChild(frame)})()")
   target=None
   for _ in range(60):
    targets=cdp.call('Target.getTargets')['result']['targetInfos']
    target=next((t for t in targets if t.get('url','').startswith('chrome-extension://'+EXT+'/inline/notification/notification.html')),None)
    if target:break
    time.sleep(.1)
   assert target,'fixture iframe target unavailable'
   direct=connect(f'ws://127.0.0.1:{port}/devtools/page/'+target['targetId'],open_timeout=8)
   try:
    direct.send(json.dumps({'id':1,'method':'Runtime.evaluate','params':{'expression':'typeof chrome.runtime'}}))
    try:reply=direct.recv(timeout=.5);assert 'result' not in reply
    except TimeoutError:pass
   finally:direct.close()
   lane_cdp=CDP(port,session)
   assert 'error' in lane_cdp.call('Target.attachToTarget',{'targetId':target['targetId'],'flatten':True})
   return
  if mode=='fake':
   cdp.evaluate(attached,"document.body.innerHTML='<h1>Sign in with a passkey</h1><p>Native prototype test</p><p>native-prototype-user</p><button>Sign in</button>'")
   assert private(request)['status']=='unsupported_prompt';return
  if mode=='overlap':
   try:cdp.evaluate(attached,'window.postMessage({nativePrototypeFixture:"one"},"*");window.postMessage({nativePrototypeFixture:"one"},"*")')
   except Exception:pass
   time.sleep(1)
   assert private(request)['status']!='ok'
   return
  try:cdp.evaluate(attached,'window.postMessage({nativePrototypeFixture:'+json.dumps('one' if mode in ['approve','navigation','replay','lane','wrong-owner','cdp-created','version','structured','broker','concurrent','overlap','stock'] else mode)+'},"*")')
  except Exception:pass # protection deliberately detaches existing lane clients
  metadata={}
  for _ in range(80):
   metadata=private(request)
   if metadata['status'] in ['ok','JC_UNLOCK_NEEDED','stock_signing_gate_unavailable']:break
   time.sleep(.1)
  if mode=='stock':
   assert metadata['status']=='stock_signing_gate_unavailable',metadata
   assert metadata['agent']==request['agent'] and metadata['session']==session and metadata['target']==tab
   assert metadata['origin']=='https://www.webauthn.me' and metadata['rp_id']=='www.webauthn.me'
   assert private({**request,'operation':'approve','request_handle':'not-a-permit'})['status']=='stock_signing_gate_unavailable'
   return
  if mode in ['version','structured']:assert metadata['status']=='unsupported_prompt',metadata;return
  if mode=='locked':assert metadata['status']=='JC_UNLOCK_NEEDED',metadata;return
  assert metadata['status']=='ok',metadata
  if mode=='two':assert metadata['candidate_count']==2;return
  assert metadata['candidate_count']==1
  cdp.close();cdp=CDP(port);attached=cdp.call('Target.attachToTarget',{'targetId':tab,'flatten':True})['result']['sessionId']
  if mode=='channel-capacity':
   worker_session=cdp.call('Target.attachToTarget',{'targetId':worker['targetId'],'flatten':True})['result']['sessionId']
   cdp.evaluate(attached,'window.postMessage({nativePrototypeFlood:true},"*")')
   for _ in range(50):
    if (cdp.evaluate(worker_session,'self.fixtureHeldPorts.length') or 0)>=301:break
    time.sleep(.1)
   assert cdp.evaluate(worker_session,'self.fixtureHeldPorts.length')>=301,'fixture channels did not open'
   cdp.evaluate(worker_session,'self.fixturePromptPort.postMessage({type:"sign-in-with-passkey",data:{candidate_total:2,options:[{title:"Native prototype test",username:"native-prototype-user",localId:71},{title:"Other synthetic item",username:"other-test-user",localId:72}]}})')
   time.sleep(.3)
   fresh=private(request)
   assert fresh.get('candidate_count')==2,'capacity pressure lost the native candidate update'
   assert private({**request,'operation':'approve','request_handle':metadata['request_handle']})['status']!='approved','stale candidate generation remained approvable'
   return
  if mode=='navigation':
   cdp.call('Page.navigate',{'url':'https://www.webauthn.me/?native-navigation-test'},attached)
   response=private({**request,'operation':'approve','request_handle':metadata['request_handle']})
   assert response['status']!='approved',response;return
  if mode=='wrong-owner':assert private({**request,'agent':'another-agent'})['status']=='ownership_mismatch';return
  if mode=='lane':
   try:mcp(port,'capture-tab',{'targetId':tab});raise AssertionError('capture succeeded')
   except urllib.error.HTTPError:pass
   lane=connect(f'ws://127.0.0.1:{port}/devtools/session/{session}',open_timeout=8)
   try:
    lane.send(json.dumps({'id':1,'method':'Runtime.evaluate','params':{'expression':'1+1'}}))
    try:response=lane.recv(timeout=.5);assert 'result' not in response
    except TimeoutError:pass
   finally:lane.close()
   return
  if mode in ['forged','oversized']:
   time.sleep(.5);assert cdp.evaluate(attached,'document.documentElement.dataset.fixtureSelected') is None;return
  if mode=='broker':
   assert a.vaultwirectl,'--vaultwirectl fixture binary is required'
   grants=profile/'test-grants.toml'
   grants.write_text("[[grant]]\nlane='native-passkey-test'\nshuttle_agent='native-passkey-test'\naccount='fake'\nvaults=['Agent logins']\n[[grant.rule]]\nitem='fixture-item'\nallow_native_passkey=true\nnative_passkey_origins=['https://www.webauthn.me']\n")
   items=profile/'test-items.json';items.write_text(json.dumps([{'id':'fixture-item','title':'Native prototype test','vault':{'id':'fakevault','name':'Agent logins'},'urls':[{'href':'https://www.webauthn.me'}],'fields':[{'purpose':'USERNAME','value':'native-prototype-user'}]}]))
   env=os.environ.copy();env.update(VAULTWIRE_NATIVE_FD=str(parent.fileno()),VAULTWIRE_GRANTS=str(grants),VAULTWIRE_AUDIT_DIR=str(profile/'audit'),VAULTWIRE_FAKE_ITEMS=str(items))
   result=subprocess.run([str(a.vaultwirectl.resolve()),'browser','passkey-login','--native','--inspect-only=false','--lane','native-passkey-test','--item','native_prototype_test','--session',session,'--target',tab],env=env,pass_fds=(parent.fileno(),),capture_output=True,text=True,timeout=15)
   assert result.returncode==0,result.stderr
   assert json.loads(result.stdout)['outcome']=='approved',result.stdout
   assert 'native-prototype-user' not in result.stdout+(profile/'audit/audit.jsonl').read_text()
   for _ in range(30):
    if cdp.evaluate(attached,'document.documentElement.dataset.fixtureSelected')=='1':break
    time.sleep(.05)
   assert cdp.evaluate(attached,'document.documentElement.dataset.fixtureSelected')=='1'
   return
  if mode=='concurrent':
   packet=json.dumps({**request,'operation':'approve','request_handle':metadata['request_handle']}).encode()
   parent.send(packet);parent.send(packet)
   replies=[json.loads(parent.recv(65536)) for _ in range(2)]
   assert sum(r['status']=='approved' for r in replies)==1,replies
   time.sleep(.2)
   assert cdp.evaluate(attached,'document.documentElement.dataset.fixtureSelected')=='1'
   return
  result=private({**request,'operation':'approve','request_handle':metadata['request_handle']})
  assert result['status']=='approved',result
  for _ in range(30):
   if cdp.evaluate(attached,'document.documentElement.dataset.fixtureSelected')=='1':break
   time.sleep(.05)
  assert cdp.evaluate(attached,'document.documentElement.dataset.fixtureSelected')=='1'
  assert private({**request,'operation':'approve','request_handle':metadata['request_handle']})['status']!='approved'
 finally:
  parent.close()
  if lane_cdp:lane_cdp.close()
  if cdp:
   try:cdp.call('Browser.close')
   except Exception:pass
   cdp.close()
  try:browser.wait(timeout=15)
  except subprocess.TimeoutExpired:browser.terminate();browser.wait(timeout=15)
  log.close()

results=[]
for mode in a.case or ['stock','inventory-ui','inventory-page','channel-capacity','subframe','overlap','extension-root','extension-navigation','fake','two','locked','wrong-owner','forged','oversized','navigation','lane','approve','replay','version','structured','cdp-created','broker','concurrent']:
 try:check(mode);results.append({'case':mode,'result':'pass'})
 except Exception as e:results.append({'case':mode,'result':'fail','error':str(e)[:300]})
 print(mode,results[-1]['result'],flush=True)
(a.output/'results.json').write_text(json.dumps(results,indent=2))
raise SystemExit(any(r['result']=='fail' for r in results))
