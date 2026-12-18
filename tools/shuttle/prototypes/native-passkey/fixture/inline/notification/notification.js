const registrationMode = new URLSearchParams(location.search).get('mode') || '';
if (registrationMode.startsWith('registration-')) {
  // Modeled on 1Password 8.12.44.33: the vault button opens its menu on a
  // pointer press (seen live) and shows "<account> <vault>"; the menu is a
  // MenuList (ul[role=menu]) with an account group label and one
  // li[role=menuitemcheckbox] per vault that selects on mouseup only (its
  // React onMouseUp), not on click or pointerup. In registration-stuck the
  // entries ignore everything, so Shuttle must not press Save.
  document.body.innerHTML = '<div data-testid="save-passkey"><button aria-haspopup="menu" aria-expanded="false">' +
    '<span>Fixture account</span><span id="vault-name">Default vault</span></button>' +
    '<button data-testid="save-new-vault-item">Save</button></div>';
  const startsElsewhere = registrationMode === 'registration-choose' || registrationMode === 'registration-stuck';
  let chosenVault = startsElsewhere ? 'defaultvault' : 'fakevault';
  if (!startsElsewhere) document.getElementById('vault-name').textContent = 'Fixture vault';
  const trigger = document.querySelector('[aria-haspopup]');
  trigger.addEventListener('pointerdown', () => {
    if (document.querySelector('[role=menu]')) return;
    trigger.setAttribute('aria-expanded', 'true');
    const menu = document.createElement('ul');
    menu.setAttribute('role', 'menu');
    const label = document.createElement('li');
    label.textContent = 'FIXTURE ACCOUNT';
    menu.appendChild(label);
    for (const [title, id] of [['Default vault', 'defaultvault'], ['Other vault', 'othervault'], ['Fixture vault', 'fakevault']]) {
      const entry = document.createElement('li');
      entry.setAttribute('role', 'menuitemcheckbox');
      entry.dataset.testId = 'popup-header-new-item-category';
      entry.setAttribute('aria-checked', String(id === chosenVault));
      entry.innerHTML = '<div class="icon"></div><span></span>';
      entry.querySelector('span').textContent = title;
      entry.addEventListener('mouseup', () => {
        if (registrationMode === 'registration-stuck') return;
        chosenVault = id; document.getElementById('vault-name').textContent = title;
        menu.remove(); trigger.setAttribute('aria-expanded', 'false');
      });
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
