// Only synthetic protocol requests, never navigator.credentials calls.
window.addEventListener('message', event => {
  if (event.source === window && event.data?.nativePrototypeFlood) {
    globalThis.fixtureFloodPorts = Array.from({length: 300}, () => chrome.runtime.connect({name: 'fixture-pressure'}));
    document.documentElement.dataset.fixtureFlooded = '300';
    return;
  }
  if (event.source === window && event.data?.nativePrototypeInventory) {
    chrome.runtime.sendMessage({name: 'get-item-list-entries'}, response => {
      void chrome.runtime.lastError;
      if (response?.data) document.documentElement.dataset.fixtureInventory = String(response.data.length);
    });
    return;
  }
  if (event.source !== window || !event.data?.nativePrototypeFixture) return;
  const mode = event.data.nativePrototypeFixture;
  chrome.runtime.sendMessage({name: 'get-credential', data: {mediation: 'required',
    publicKey: {rpId: location.hostname}, fixtureMode: mode}}, () => {});
});
chrome.runtime.onMessage.addListener(message => {
  if (message.fixturePrompt) {
    const iframe = document.createElement('iframe');
    iframe.src = chrome.runtime.getURL('inline/notification/notification.html') + '?mode=' + message.fixturePrompt;
    iframe.id = 'native-prototype-fixture';
    document.body.appendChild(iframe);
  }
  if (message.fixtureSelected) document.documentElement.dataset.fixtureSelected = String(message.fixtureSelected);
});
