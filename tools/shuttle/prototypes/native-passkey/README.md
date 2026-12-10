# Stock native passkey inspection prototype

The Chromium 159 port is deliberately unable to approve real passkeys. It
accepts the pinned stock 1Password background hash, not the modified adapter.
`prepare_extension.py SOURCE DESTINATION` copies all extension files unchanged.
The synthetic fixture remains separate and cannot sign any credential.

The inherited Unix socket, request ownership, document and origin binding,
expiry, replay checks, audit ordering in vaultwire, and lane access guards are
retained from the shop prototype. The browser blocks real `get-credential`
requests before the stock handler runs and reports
`stock_signing_gate_unavailable`. Real approval returns that refusal too.
No passkey, username, assertion or private key is needed for this negative test.

Stock Universal Sign On can call its signing helper before it emits a prompt.
The legacy prompt exposes no immutable item identity or full candidate total.
A prompt selection permit therefore cannot preserve the shop design's safety
checks. No claim is made that every possible browser-only implementation is
impossible. A reviewed gate below every stock signing route and a trusted
metadata projection would be needed before enabling real requests.

`--shuttle-native-passkey-fixture` enables only the exact credential-free
fixture. Its approval tests establish port and permit behavior, never native
1Password signing or server authentication. Never deploy this prototype or
replace a running browser with it. Use a separate profile and loopback port.
