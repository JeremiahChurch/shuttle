window.addEventListener('message', event => {
  if (event.source !== window || !event.data?.nativePrototypeFixture) return;
  const mode = event.data.nativePrototypeFixture;
  chrome.runtime.sendMessage({name: 'get-credential', data: {mediation: mode === 'conditional' ? 'conditional' : 'required',
    publicKey: {rpId: location.hostname, allowCredentials: mode === 'filtered-request' ? [{type: 'public-key', id: 'synthetic-public-id'}] : []}, fixtureMode: mode}}, () => {void chrome.runtime.lastError;});
});
document.documentElement.dataset.fixtureContentReady = '1';
window.addEventListener('message', event => {
  if (event.source !== window || !event.data?.fixtureAccountOperation) return;
  document.documentElement.dataset.fixtureAccountReply = 'waiting';
  chrome.runtime.sendMessage({name: event.data.fixtureAccountOperation,
    data: {proof: 'synthetic', delayed: !!event.data.delayed}}, response => {
    void chrome.runtime.lastError;
    document.documentElement.dataset.fixtureAccountReply = response?.data?.complete === true ? '1' : '0';
  });
});
chrome.runtime.onMessage.addListener((message, sender, reply) => {
  if (message.name === 'fixture-account-configuration') reply({type:'Success', data:{complete:true}});
  if (message.name === 'fixture-prompt-id') reply('synthetic-request-id');
});
chrome.runtime.onMessage.addListener(message => {
  if (message.fixturePrompt) {
    const iframe = document.createElement('iframe');
    iframe.src = chrome.runtime.getURL('inline/universal-sign-on/universal-sign-on.html') + '?mode=' + message.fixturePrompt;
    iframe.id = 'native-prototype-fixture';
    document.body.appendChild(iframe);
  }
  if (message.fixtureSelected) document.documentElement.dataset.fixtureSelected = String(message.fixtureSelected);
});

window.addEventListener('message', event => {
  if (event.origin === 'chrome-extension://aeblfdkhhhdcdjpifhhbdiojplfjncoa' && event.data?.fixturePresentationReady)
    document.documentElement.dataset.fixtureRefreshed = '1';
});

window.addEventListener('message', event => {
  if (event.source !== window || !event.data?.fixtureRegistration) return;
  chrome.runtime.sendMessage({name:'create-credential',data:{publicKey:{
    rp:{id:event.data.wrongRP?'example.com':location.hostname},
    user:{name:'vaultwire-disposable-fixture'}}}}, response => {
    void chrome.runtime.lastError;
    document.documentElement.dataset.fixtureRegistered = response?.data?.type === 'create-credential-success' ? '1' : '0';
  });
});
