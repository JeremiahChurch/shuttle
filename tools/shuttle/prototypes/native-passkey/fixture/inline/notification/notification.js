const mode = new URLSearchParams(location.search).get('mode');
const port = chrome.runtime.connect({name: 'passkey-signin-prompt/fixture?reqId=fixture'});
port.onMessage.addListener(() => {});
const select = () => port.postMessage({type: 'select-passkey-item', data: {localId: 71}});
document.querySelector('#select').onclick = select;
document.addEventListener('keydown', event => {if (event.key === 'Enter') select();});
if (mode === 'forged') setTimeout(select, 300);
if (mode === 'oversized') setTimeout(() => port.postMessage({type: 'select-passkey-item', data: {localId: 71}, padding: 'x'.repeat(300000)}), 300);
