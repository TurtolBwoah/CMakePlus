#!/usr/bin/env python3
"""Runs install.sh (install.ps1 on Windows) against a folder of packaged zips,
served on localhost the way a GitHub release serves them. Installs twice, to
cover updating. On Windows it changes the user PATH, so run it on CI.

    python3 tools/test_install.py dist
"""
import functools
import http.server
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def main(dist):
    with tempfile.TemporaryDirectory() as tmp:
        site, home = os.path.join(tmp, "site"), os.path.join(tmp, "home")
        shutil.copytree(dist, site)
        os.mkdir(home)
        handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=site)
        server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        base = f"http://127.0.0.1:{server.server_port}/"
        assets = [{"name": n, "browser_download_url": base + n} for n in os.listdir(site) if n.endswith(".zip")]
        # A release with no Windhover download comes first, like the Clang releases do.
        with open(os.path.join(site, "releases.json"), "w") as f:
            json.dump([{"assets": []}, {"assets": assets}], f)

        env = dict(os.environ, HOME=home, SHELL="/bin/bash", WINDHOVER_API=base + "releases.json",
                   WINDHOVER_HOME=os.path.join(home, "wh"), no_proxy="127.0.0.1")
        windows = os.name == "nt"
        # Inherited from PowerShell 7, it stops Windows PowerShell finding its own commands.
        env.pop("PSMODULEPATH", None)  # os.environ upper-cases names on Windows
        cmd = (["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", os.path.join(ROOT, "install.ps1")]
               if windows else ["sh", os.path.join(ROOT, "install.sh")])
        for _ in range(2):
            subprocess.run(cmd, env=env, check=True)
        server.shutdown()

        wind = os.path.join(home, "wh", "bin", "wind" + (".exe" if windows else ""))
        subprocess.run([wind, "--version"], check=True)
        if not windows:
            rc = ".bash_profile" if sys.platform == "darwin" else ".bashrc"
            with open(os.path.join(home, rc)) as f:
                assert f.read().count("export PATH=") == 1, "PATH line added more than once"
    print("install test passed")


if __name__ == "__main__":
    main(sys.argv[1])
