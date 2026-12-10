window.addEventListener('message', event => {
  if (event.source !== window || !event.data?.nativePrototypeFixture) return;
  const mode = event.data.nativePrototypeFixture;
  chrome.runtime.sendMessage({name: 'get-credential', data: {mediation: mode === 'conditional' ? 'conditional' : 'required',
    publicKey: {rpId: location.hostname, allowCredentials: mode === 'filtered-request' ? [{type: 'public-key', id: 'synthetic-public-id'}] : []}, fixtureMode: mode}}, () => {void chrome.runtime.lastError;});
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
