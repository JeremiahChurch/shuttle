// Credential-free stock-protocol fixture. No WebAuthn or signing implementation.
const requests = new Map();
chrome.runtime.onMessage.addListener((message, sender, reply) => {
  if (message.name === 'get-settings-configuration') {
    const mode = message.data?.mode;
    reply({type: 'Success', data: {resolvedSettings: {autoSubmitLogins: mode === 'auto-submit'},
      managedSettings: mode === 'managed' ? {autoSubmitLogins: {}} : {}}});
    return false;
  }
  if (message.name === 'get-credential' && sender.tab) {
    const mode = message.data.fixtureMode || 'one';
    requests.set(sender.tab.id, {mode, reply, count: 0});
    if (mode === 'auto-sign' || mode === 'legacy-sign') fixtureSigningBoundary();
    chrome.tabs.sendMessage(sender.tab.id, {fixturePrompt: mode});
    return true;
  }
  if (message.name === 'uso-configuration' && sender.tab) {
    const state = requests.get(sender.tab.id);
    if (!state) return false;
    state.queries = (state.queries || 0) + 1;
    const generation = state.queries;
    const item = {accountUuid: 'FAKEACCOUNT', vaultUuid: 'fakevault', itemUuid: 'fixture-item'};
    if (state.mode === 'missing-id') delete item.accountUuid;
    if (state.mode === 'wrong-id') item.itemUuid = 'other-item';
    const entry = {type: 'passkey', data: {title: 'Native prototype test', subtitle: 'native-prototype-user',
      icon: '', item, mediation: state.mode === 'conditional-entry' ? 'conditional' : 'required', userVerificationRequired: false}};
    const entries = state.mode === 'two' || state.mode === 'hidden-two' || (state.mode === 'out-of-order' && generation > 1) ? [entry, {...entry, data: {...entry.data, item: {...item, itemUuid: 'second-item'}}}] : [entry];
    if (state.mode === 'autofill') entry.type = 'autofill';
    if (state.mode === 'malformed-row') entries.push({});
    const result = {type: state.mode === 'pending' ? 'pending' : 'entry-list', data: entries};
    if (state.mode === 'fill-state') result.fillSessionState = {type: 'sign-in-with-flow-started'};
    if (state.mode === 'null-result') { reply({type: 'Success', data: null}); return false; }
    const response = {type: 'Success', data: {ok: state.mode !== 'error', data: {state: result}}};
    if (state.mode === 'out-of-order' && generation === 1) {
      setTimeout(() => reply(response), 400);
      return true;
    }
    reply(response);
    const changes = {'items-update': 'items-updated', 'accounts-update': 'accounts-and-vaults-changed', 'lock-update': 'lock-state-changed'};
    if (changes[state.mode]) setTimeout(() => chrome.tabs.sendMessage(sender.tab.id, {name: changes[state.mode]}), 250);
    return false;
  }
  if (message.name === 'uso-click-entry' && sender.tab) {
    const state = requests.get(sender.tab.id);
    if (state && message.data.type === 'passkey') {
      if (state.mode === 'post-selection-refresh') chrome.tabs.sendMessage(sender.tab.id, {fixtureRefresh: true});
      if (state.mode === 'wrong-signing-route') fixtureSigningBoundary();
      if (state.mode === 'expired-signing' || state.mode === 'disconnect-signing')
        setTimeout(() => fixtureAuthorizedAction(state, sender.tab.id), state.mode === 'expired-signing' ? 10500 : 300);
      else fixtureAuthorizedAction(state, sender.tab.id);
      if (state.mode === 'double-sign') fixtureAuthorizedAction(state, sender.tab.id);
    }
    reply({type: 'Success', data: {ok: true}});
    return false;
  }
  if (['autofill-item', 'perform-inline-action', 'update-settings-configuration', 'fixture-unknown'].includes(message.name)) {
    if (sender.tab) chrome.tabs.sendMessage(sender.tab.id, {fixtureSelected: 999});
    reply({type: 'Success'});
    return false;
  }
});

function fixtureSigningBoundary() { return 1; }

function fixtureAuthorizedAction(state, tabId) { fixtureSigningBoundary(); state.count++; chrome.tabs.sendMessage(tabId, {fixtureSelected: state.count}); }
