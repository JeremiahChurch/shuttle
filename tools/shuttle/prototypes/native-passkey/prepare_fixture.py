#!/usr/bin/env python3
"""Generate a disposable, credential-free extension with the public 1Password ID."""
import argparse,json,shutil
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('source_manifest',type=Path);p.add_argument('destination',type=Path);p.add_argument('--version',default='8.12.46.29');a=p.parse_args()
if a.destination.exists():p.error('fixture destination must be new')
shutil.copytree(Path(__file__).parent/'fixture',a.destination)
(a.destination/'background').mkdir()
shutil.move(a.destination/'background.js',a.destination/'background/background.js')
manifest={'manifest_version':3,'name':'Native passkey synthetic fixture','version':a.version,'key':json.loads(a.source_manifest.read_text())['key'],'permissions':['tabs'],'background':{'service_worker':'background/background.js'},'content_scripts':[{'matches':['https://www.webauthn.me/*','https://example.com/*','https://account.1password.com/*'],'all_frames':True,'js':['content.js'],'run_at':'document_idle'}],'web_accessible_resources':[{'resources':['inline/notification/*','inline/universal-sign-on/*'],'matches':['https://www.webauthn.me/*']} ]}
(a.destination/'manifest.json').write_text(json.dumps(manifest))
