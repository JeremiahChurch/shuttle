const registrationMode = new URLSearchParams(location.search).get('mode') || '';
if (registrationMode.startsWith('registration-')) {
  // Like the real prompt: the vault menu opens on a pointer press only and
  // lists vaults as menuitemcheckbox entries.
  document.body.innerHTML = '<div data-testid="save-passkey"><button aria-haspopup="menu" aria-expanded="false">Default vault</button>' +
    '<button data-testid="save-new-vault-item">Save</button></div>';
  let chosenVault = registrationMode === 'registration-choose' ? 'defaultvault' : 'fakevault';
  const trigger = document.querySelector('[aria-haspopup]');
  trigger.addEventListener('pointerdown', () => {
    if (document.querySelector('[role=menu]')) return;
    trigger.setAttribute('aria-expanded', 'true');
    const menu = document.createElement('div');
    menu.setAttribute('role', 'menu');
    for (const [title, id] of [['Default vault', 'defaultvault'], ['Fixture vault', 'fakevault']]) {
      const entry = document.createElement('div');
      entry.setAttribute('role', 'menuitemcheckbox');
      entry.textContent = title;
      entry.onclick = () => {chosenVault = id; menu.remove(); trigger.setAttribute('aria-expanded', 'false');};
      menu.appendChild(entry);
    }
    document.body.appendChild(menu);
  });
  const port = chrome.runtime.connect({name:'passkey-save-prompt/fixture?reqId=fixture'});
  port.onMessage.addListener(() => {});
  document.querySelector('[data-testid=save-new-vault-item]').onclick = () => {
    const destination = {accountUuid:registrationMode==='registration-wrong-account'?'OTHERACCOUNT':'FAKEACCOUNT',
      vaultUuid:registrationMode==='registration-wrong-vault'?'othervault':chosenVault};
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
