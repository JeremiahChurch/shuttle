const mode = new URLSearchParams(location.search).get('mode');
let current;
chrome.runtime.sendMessage({name: 'uso-configuration', data: {isFirstRender: true}}, response => {
  void chrome.runtime.lastError;
  current = response?.data?.data?.state?.data?.[0];
  document.querySelector('button').onclick = () => chrome.runtime.sendMessage({name: 'uso-click-entry', data: current});
  if (mode === 'forged') setTimeout(() => document.querySelector('button').click(), 100);
  if (mode === 'alternate') setTimeout(() => chrome.runtime.sendMessage({name: 'autofill-item', data: current}), 100);
  if (mode === 'settings-mutation') setTimeout(() => chrome.runtime.sendMessage({name: 'update-settings-configuration', data: {autoSubmitLogins: true}}), 100);
  if (mode === 'unknown-action') setTimeout(() => chrome.runtime.sendMessage({name: 'fixture-unknown'}), 100);
});

if (mode === 'expired-action') {
  const original = chrome.runtime.sendMessage.bind(chrome.runtime);
  chrome.runtime.sendMessage = (...args) => args[0]?.name === 'uso-click-entry'
    ? new Promise(resolve => setTimeout(() => resolve(original(...args)), 2500)) : original(...args);
}

if (mode === 'out-of-order') chrome.runtime.sendMessage({name: 'uso-configuration', data: {isFirstRender: false}}, () => {void chrome.runtime.lastError;});

chrome.runtime.onMessage.addListener(message => {
  if (message.fixtureRefresh) chrome.runtime.sendMessage({name: 'uso-configuration', data: {isFirstRender: false}}, response => {
    void chrome.runtime.lastError;
    if (response?.type === 'Success') parent.postMessage({fixturePresentationReady: true}, '*');
  });
});
