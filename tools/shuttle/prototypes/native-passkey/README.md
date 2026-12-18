# Stock Universal Sign On broker preview

The separate browser build observes authenticated stock USO entry lists and
sends an exact-entry action under a private one-use permit. It retains the
complete passkey count and account/vault/item tuple. A browser-owned breakpoint
at the pinned stock webAuthnLogin wrapper stops signing before authorization.
A matching USO caller and live document/worker checks allow one resume.

Only an explicit top-level required request, exact HTTPS relying-party host,
and one complete matching passkey are supported. Conditional, legacy, pending,
continuation and unknown states refuse. No vendor extension bytes are edited.
Unknown versions or source/caller locations refuse. The default broker command
inspects only; a separate explicit approval records authorization first.

Setup does not admit a ceremony. The launcher first sends `prepare` over its
private socket, binding the operator's agent and session. The pinned content
script can complete first-party 1Password account setup only in that session.
Both account setup requests and their replies stop when the trial is armed.
The pinned top-level extension UI may also initialize its signed-in configuration
and item details before arming; those requests and their pending replies freeze
at arming too. No account
or hydration payload is logged. After the operator confirms sign-in and unlock,
the launcher sends `arm` over its private socket, binding the agent, session,
target, exact HTTPS origin and current document. Startup authentication requests
and requests from other tabs cannot activate protection. Unsupported requests
refuse without locking setup. Only the bound supported request starts the
ceremony; arming itself neither selects an entry nor permits signing.

The private `toolbar` diagnostic supports `open-menu`, `click-onepassword` and
`status` only for the prepared agent/session's active target before arming.
It dispatches the real puzzle-piece and 1Password menu-button callbacks after
checking that the controls are drawn and enabled. It never forces a popup API
or opens a replacement page. A successful toolbar
check requires the actual extension popup widget to be both loaded and visible.
The launcher exposes these as `open-menu`, `click-onepassword` and
`toolbar-status` at its operator preparation prompt. This private transport is
not an added public MCP or page-automation capability.

`focus-popup` assigns native view focus and focuses one visible, enabled, empty
password input. Status distinguishes widget activity, content focus and view
focus; widget visibility alone cannot prove input readiness. The optional
`test-password-input` diagnostic inserts one fixed public dummy string through
the native text client, verifies that exact string and sends Enter to the popup
renderer. It accepts no password or script argument and refuses existing input,
disabled fields, replay and armed ceremonies. Never invoke it on an operator's
account without an explicit request for the failed-password test. Isolated
fixtures verify trusted Enter delivery, submission once and refusal cases.

Run the credential-free browser fixtures with:

```sh
python3 tools/shuttle/prototypes/native-passkey/prepare_fixture.py \
  /path/to/stock/manifest.json /path/to/new-fixture
python3 tools/shuttle/prototypes/native-passkey/browser_test.py \
  --browser /path/to/separate-browser --fixture /path/to/new-fixture \
  --vaultwirectl /path/to/dogfoodfake-vaultwirectl --output /path/to/new-results
```

The fixture has no WebAuthn implementation, key or credential. Its synthetic
signing boundary only returns a constant. Tests distinguish action delivery
from crossing that guarded boundary. The fixture switch accepts only the exact
synthetic background pin and must never be used for a native trial.

Keep the broker process, inherited Unix sequenced socket, grants, backend and
browser-wide debugging outside untrusted lanes. This preview does not sandbox a
same-user shell. Trusted browser debugging must not disable or resume its
signing guard. A refused pause remains attached until owned process exit.

The separately prepared native operator trial must join current grant/item
approval, a consumed stock signing lease, and WebAuthn.io server verification.
Fixture success is not proof of native authentication. Installation is a later
operator action after that disposable trial succeeds.
