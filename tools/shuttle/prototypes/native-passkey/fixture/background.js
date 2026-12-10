// Synthetic metadata fixture. It holds no credentials and never signs.
const requests = new Map();
chrome.runtime.onMessage.addListener((message, sender, reply) => {
  if (message.name !== 'get-credential' || !sender.tab) return false;
  const mode = message.data.fixtureMode || 'one';
  requests.set(sender.tab.id, {mode, reply, count: 0});
  chrome.tabs.sendMessage(sender.tab.id, {fixturePrompt: mode});
  return true;
});
chrome.runtime.onConnect.addListener(port => {
  if (!port.name.startsWith('passkey-signin-prompt/') || !port.sender.tab) return;
  const state = requests.get(port.sender.tab.id);
  if (!state) return;
  const candidate = {title: 'Native prototype test', username: 'native-prototype-user', localId: 71,
    account_id: 'FAKEACCOUNT', vault_id: 'fakevault', item_id: 'fixture-item'};
  if (state.mode === 'locked') port.postMessage({type: 'b5x-locked', data: {}});
  else port.postMessage({type: 'sign-in-with-passkey', data: {
    candidate_total: state.mode === 'two' ? 2 : 1, options: state.mode === 'two' ? [candidate, {...candidate, localId: 72}] : [candidate]}});
  port.onMessage.addListener(message => {
    if (message.type === 'select-passkey-item' && message.data.localId === 71) {
      state.count++;
      chrome.tabs.sendMessage(port.sender.tab.id, {fixtureSelected: state.count});
    }
  });
});
