#!/bin/sh
# Make build/agentswarm.plugin: the file to save the plugin in a claude.ai account.
set -e
cd "$(dirname "$0")/.."
mkdir -p build
rm -f build/agentswarm.plugin
python3 - <<'END'
import os, zipfile
parts = [".claude-plugin", "hooks", "scripts", "skills", "src", "vendor", "clients", "docs", "README.md", "LICENSE"]
with zipfile.ZipFile("build/agentswarm.plugin", "w", zipfile.ZIP_DEFLATED) as z:
    for part in parts:
        if os.path.isfile(part):
            z.write(part)
        for folder, _, files in os.walk(part):
            for f in sorted(files):
                if ".claude-plugin/types" not in folder and "__pycache__" not in folder:
                    z.write(os.path.join(folder, f))
print("build/agentswarm.plugin", os.path.getsize("build/agentswarm.plugin"), "bytes")
END
