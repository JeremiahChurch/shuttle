const registrationMode = new URLSearchParams(location.search).get('mode') || '';
if (registrationMode.startsWith('registration-')) {
  document.body.innerHTML = '<div data-testid="save-passkey"><button data-testid="save-new-vault-item">Save</button></div>';
  const port = chrome.runtime.connect({name:'passkey-save-prompt/fixture?reqId=fixture'});
  port.onMessage.addListener(() => {});
  document.querySelector('button').onclick = () => {
    const destination = {accountUuid:registrationMode==='registration-wrong-account'?'OTHERACCOUNT':'FAKEACCOUNT',
      vaultUuid:registrationMode==='registration-wrong-vault'?'othervault':'fakevault'};
    const message = registrationMode==='registration-update'
      ? {type:'update-passkey-save',data:{itemSpecifier:{accountUuid:'FAKEACCOUNT',vaultUuid:'fakevault',itemUuid:'existing'}}}
      : {type:'new-passkey-save',data:{accountVaultUuid:destination}};
    port.postMessage(message);
    if (registrationMode==='registration-replay') port.postMessage(message);
  };
} else {
const mode = new URLSearchParams(location.search).get('mode');
const port = chrome.runtime.connect({name: 'passkey-signin-prompt/fixture?reqId=fixture'});
port.onMessage.addListener(() => {});
const select = () => port.postMessage({type: 'select-passkey-item', data: {localId: 71}});
document.querySelector('#select').onclick = select;
document.addEventListener('keydown', event => {if (event.key === 'Enter') select();});
if (mode === 'forged') setTimeout(select, 300);
if (mode === 'oversized') setTimeout(() => port.postMessage({type: 'select-passkey-item', data: {localId: 71}, padding: 'x'.repeat(300000)}), 300);

}
