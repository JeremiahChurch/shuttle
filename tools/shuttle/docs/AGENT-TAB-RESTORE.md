# Restoring closed agent tabs and windows

Reopening a closed agent tab retains its identity and storage partition. The
same repair applies to recently closed groups/windows and to eligible entries
in Chromium's existing full-session restore. It does not introduce a new
startup preference or resurrect tabs discarded by a session's normal cleanup.

The defect had two causes. `BrowserLiveTabContext::GetExtraDataForTab` did not
save ownership, and `browser_tabrestore.cc` explicitly recreated every restored
tab in the ordinary user's partition and discarded its group. Keeping a saved
group name would not repair storage isolation because group names are display
text and a last-tab close can destroy the group and its window.

## Ownership and policy

- `SessionManager::CaptureRestoreData` saves the stable agent id, the identity's
  creation time, the former Shuttle session id and viewport policy in the
  existing session system's per-tab `extra_data`. It records no credentials,
  form bodies or cookies. The creation time prevents deletion and recreation
  of an agent with the same id from inheriting old tabs.
- Recently closed tabs/windows capture the metadata through
  `BrowserLiveTabContext`. Live lease insertion, navigation and emulation
  changes update the existing session log. Session-log rebuilds include it.
  The metadata therefore survives loss of a tab group or browser window.
- `chrome::CanRestoreTab` checks ownership before creating a window or selecting
  its active tab. Deleted identities and legacy grouped entries without
  reliable ownership are dropped. They never fall back to the user's storage.
  If the selected tab is rejected, the first surviving tab becomes selected;
  if every tab is rejected, no empty restore window is created. A rejected half of a
  split leaves its surviving tab as a normal, identity-owned tab. Nested
  group/split requests with no surviving members return before creating,
  showing or closing a context; obsolete metadata is removed.
- `CreateRestoredTab` chooses the agent's fixed partition before creating any
  WebContents or restoring navigation entries. Session storage is captured and
  restored using that partition's namespace, rather than the user's default
  namespace. The first restored network request therefore uses agent storage.
- A session lease is attached before navigation. The old session is reused
  only if it still belongs to that identity; otherwise its latest session or
  a new session is used. Current agent/master sound policy applies immediately.
- After insertion, `FinishRestoredTab` joins or recreates the identity's group.
  Current registry visuals take precedence over old saved group visuals, so
  reopening an old tab cannot roll back a later rename or color change.
- Width, height, content scale, device scale factor and mobile viewport mode
  are reapplied through the agent's internal emulation client. Zero dimensions
  retain CDP's follow-native-size behavior. Obsolete CDP connections and target
  ids are not restored. Cookies remain in their existing fixed partition.
- Agent restores initialize their renderer widget after installing the isolated
  sessionStorage namespace and before applying emulation or loading the saved
  navigation. A renderer-less restore retained dimensions but silently lost
  device pixel ratio and mobile screen policy. This eagerly initializes restored
  agent renderers; ordinary tabs retain Chromium's lazy renderer initialization.
- Full-session group metadata is applied only when the remapped group exists.
  Agent leases create current identity groups, so their historical remapped ids
  are absent. Looking up an absent id with `GetTabGroup()` aborts the browser;
  membership must be checked before saved-group mapping or visual updates.

Ordinary ungrouped tabs use the existing restore behavior. Explicitly taking a
tab back from an agent still reopens it in ordinary storage; its new history is
then an ordinary tab. Throwaway identities can be restored only while that
exact in-memory identity still exists.

## Verification

Normal Chromium unit/browser test targets are pruned from this fork. The
integration script owns a disposable profile, ephemeral debugging port, local
HTTP server and synthetic extension with `tabs`, `tabGroups` and `sessions`
permissions. It never connects to an installed browser. The extension's
`sessions.restore` API exercises the same `TabRestoreService` used by
Ctrl-Shift-T without sending desktop keystrokes.

The standalone pruning test exercises the production header without a browser.
It covers mixed windows with a rejected split half, intact/partial/empty splits,
empty requested nested groups and splits, original historical ids, preservation
of unrelated identities, and invalid split cardinality.

For builds with allocation-token instrumentation, the runner also links the
build's C and C++ allocation-token fallback objects. These are Chromium's weak
runtime fallbacks for standalone binaries without the browser allocator shim;
the production helper and compile flags remain unchanged. From `tools/shuttle/`,
with `depot_tools` on `PATH` and an existing synchronized Linux build:

```sh
python3 scripts/test-agent-restore-pruning.py /path/to/synced/src/out/Build
```

This verifies container decisions before context creation. Native null/current
context side effects and full-session namespace persistence still require a
linked candidate's runtime checks.

From `tools/shuttle/`, after building the combined candidate:

```sh
node scripts/test-agent-restore.mjs ../../out/AgentViewportFrame/shuttle
node scripts/test-agent-restore.mjs ../../out/AgentViewportFrame/shuttle --native
```

The test covers the last agent tab after its group and original session are
gone, different agent/user cookies, the first restored request's cookies,
partition-specific session storage, current sound policy, fixed and direct CDP
viewports, mobile/DPR restoration, current name/color, a whole closed window
with two identities, a rejected selected tab with a survivor, and rejected
agent entries after deletion/recreation. Shuttle's protected ordinary home tab
remains eligible in these window fixtures; its restoration is not an agent
isolation failure. Cases where every entry is rejected are also covered by the
production pruning test. Rejected pages must send no requests.

The script then closes the owned browser with a grouped agent tab still open
and relaunches the same disposable profile with `--restore-last-session`. It
checks the first restored request's cookie, partition-specific sessionStorage,
session lease, current sound policy and mobile viewport. Page scripts report
their initial DPR and screen dimensions before test attachment, so a late
emulation repair cannot make the regression pass. Responses use `no-store` so
cookie assertions examine actual restored requests. The optional `--native`
mode renders real browser chrome on Ozone's private software display. The
script retains its profile, browser log and synthetic request evidence on
failure.

The script has to run against a linked candidate to establish runtime behavior.
A syntax check is not that proof. Also repeat the native Ctrl-Shift-T flow
manually in the candidate's disposable profile, including closing the last
agent tab in the last agent window. Legacy metadata rejection and additional
startup rejection cases require the isolated checks below.

- Close a mixed window with its selected tab in an agent that is then deleted.
  Restore it and verify the surviving identity's tab is selected and visible.
- Close a window containing only agents, delete all those identities and try
  reopening it. Verify the window is dropped and no agent URL loads.
- With the existing last-session startup preference enabled in an isolated
  profile, restart the candidate and verify both identities' first requests
  retain their partition cookies. Repeat with the selected/all identities
  deleted before restoring a saved session. Keep an ordinary tab available.
- Historical grouped entries saved before this metadata existed must be
  refused. Do not guess ownership from group titles or colors.

A new reconnect/dormant-tab feature remains separate: this repair does not
change connection-owned tab cleanup, explicit session close, idle expiry or
startup loading policy. Those lifetimes must not be changed merely to make a
restore test pass.
