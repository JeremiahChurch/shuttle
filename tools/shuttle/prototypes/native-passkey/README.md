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
