# Agent sound

Agent tabs start muted. Set each agent's sound to Default, Muted, or Unmuted in
`chrome://agents` under Edit agent. Default follows **Mute agents by default**.
**Mute all agents** overrides unmute exceptions until switched off. Changes take
effect immediately across the agent's sessions and windows, and apply to future
tabs. Ordinary user tabs retain their existing sound controls.

## Storage and precedence

The browser owns this setting because it owns every tab creation path, including
MCP, session CDP, user-created agent tabs, and renderer popups. A wrapper such as
shuttle-agent does not have to intercept every new page or reapply mute through
page scripts. There is no second config file in shuttle-agent to keep in sync.
A wrapper can use the MCP calls below when it deliberately wants sound.

Settings live in the active Chromium profile's `Preferences` file, alongside the
fork's existing agent settings. The preference names and conceptual values are:

```json
{
  "shuttle.audio": {"defaultMuted": true, "muteAllAgents": false},
  "shuttle.profiles": {
    "example-agent": {"audio": "unmuted"},
    "another-agent": {"audio": "muted"}
  }
}
```

Chromium serializes dotted preference names as nested dictionaries on disk. Use
the UI or MCP to change them, rather than editing a running profile's file.
Missing audio settings use the defaults shown above, so existing agents become
muted when first opened by a build containing this change. Missing or invalid
per-agent modes inherit the default. Setting `audio` to `default` removes the
stored override. Throwaway agents keep their overrides only in memory, and lose
them when deleted or when the browser exits. Deleting a persistent agent deletes
its override with the agent entry. Recreating the same id inherits the default.

Precedence is master mute, then the agent override, then the default. This is an
agent policy, not a site permission or a security boundary. The browser's native
tab/site sound controls still exist; use these agent settings for changes that
should follow an agent across its tabs and navigations.

## Runtime calls

Use the fork's existing MCP endpoint and `scripts/mcp-call.mjs`. Substitute the
browser's actual debugging port (first line of its `DevToolsActivePort` file):

```sh
node scripts/mcp-call.mjs <port> get-audio-settings '{}'
node scripts/mcp-call.mjs <port> update-agent '{"id":"example-agent","audio":"muted"}'
node scripts/mcp-call.mjs <port> update-agent '{"id":"example-agent","audio":"unmuted"}'
node scripts/mcp-call.mjs <port> update-agent '{"id":"example-agent","audio":"default"}'
node scripts/mcp-call.mjs <port> set-audio-settings '{"defaultMuted":true}'
node scripts/mcp-call.mjs <port> set-audio-settings '{"muteAllAgents":true}'
node scripts/mcp-call.mjs <port> set-audio-settings '{"muteAllAgents":false}'
```

`create-agent` accepts `audio` too. `get-audio-settings` returns `defaultMuted`,
`muteAllAgents`, and an `overrides` list of `{id, audio, throwaway}`. The list
includes in-memory throwaway overrides. `list-agents` returns each agent's stored
`audio` mode and resolved `audioMuted` policy. Tabs in `list-sessions` report
`audioMuted` from the actual WebContents, allowing checks without playing sound.
Unmuted means the agent policy permits sound; site permissions, native tab mute,
OS volume, and a browser-wide launch flag can still prevent audible output.

## Implementation

`SessionManager::Lease` calls `WebContents::SetAudioMuted` before insertion or
navigation. All existing allocation paths already lease their tabs here. The
fork's early `DidOpenRequestedURL` notification leases renderer popups, including
noopener windows, before their navigation. `AgentTabLease::DidFinishNavigation`
reapplies the policy after navigation. WebContents mute also survives document
and renderer changes because the stream factory belongs to the WebContents.

Runtime setting changes update all leased WebContents through weak pointers,
including popups waiting for tab-strip insertion. Group names and session ids do
not serve as config keys: all sessions belonging to the stable agent id share
its choice. A tab taken back from an agent is recreated in the user's storage
without a lease, so agent policy no longer applies. No changes are made to the
Chromium audio engine or to ordinary user tab creation.

## Validation

Compile the small production-policy test from the fork root with a C++20 or newer
compiler:

```sh
clang++ -std=c++20 -fsyntax-only -I . tools/shuttle/tests/audio_policy_test.cc
```

On a Chromium-only toolchain, use the checkout's libc++ include paths, configuration
defines, and sysroot from its compile commands. The assertions cover both default
values, both master values, each override, and corrupt stored modes.

After building, run the integration test from `tools/shuttle`:

```sh
node scripts/test-agent-audio.mjs <absolute-path-to-built-binary>
```

It launches its own headless browser on an ephemeral port, verifies the new test
profile before mutation, and tests policy changes, multiple sessions, allocation,
navigation, noopener popups, session CDP new tabs, UI editing, invalid argument
rejection, persistence across its own test launches, and throwaway storage.
It never connects to a pre-existing browser. It creates no audio streams. Failure
artifacts stay in the printed temporary directory. This test has its own launcher;
it is not automatically added to the broader smoke suite.

For the final manual check, use a separate test profile and play a local audio or
video file in an ordinary user tab and in two test agents. Confirm the ordinary
tab is audible, both agents start muted, unmuting one agent allows only its sound,
and master mute silences both agents while the ordinary tab remains audible.
Repeat after navigation and opening an agent popup. Check that taking a tab back
from an agent restores the ordinary tab's sound controls.

## Zero-code stopgap proposal

A maintainer could add `--mute-audio` to the browser launch command in its service
unit during a separately scheduled maintenance window. No service unit change or
restart is part of this implementation. The switch suppresses normal browser
audio globally, including ordinary user tabs; an agent cannot be unmuted while
it is active. It requires relaunching the browser. The fork's audio service applies
it to non-bitstream output, so it is a testing switch rather than a per-agent
policy or a guarantee about encoded audio passthrough. It belongs on the Shuttle
browser command, not on a wrapper that does not forward browser flags.
