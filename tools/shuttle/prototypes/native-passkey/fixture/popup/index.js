// Synthetic inventory metadata only. No credentials or signing.
window.inventoryCount = 0;
window.unrelatedReceived = false;
chrome.runtime.sendMessage({name: 'get-item-list-entries'}, response => {
  window.inventoryError = chrome.runtime.lastError?.message || '';
  window.inventoryCount = response?.data?.length || 0;
});
chrome.runtime.sendMessage({name: 'fixture-unrelated-large'}, response => {
  void chrome.runtime.lastError;
  window.unrelatedReceived = !!response;
});
