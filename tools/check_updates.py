"""Lists what PS2Recomp and PCSX2 have changed since the versions this project uses.

    python tools/check_updates.py

Only looks: nothing in the project is modified. PS2Recomp carries local changes, so new commits have to be
merged (git merge on top of a commit of the local changes), never copied over. For PCSX2 only the graphics
engine is used, so commits that do not touch it are counted but not listed.
"""
import json
import pathlib
import re
import ssl
import urllib.request

try:
    # Windows keeps expired certificates in its own list, and Python stumbles over them
    import certifi
    SECURE = ssl.create_default_context(cafile=certifi.where())
except ImportError:
    SECURE = ssl.create_default_context()

ROOT = pathlib.Path(__file__).resolve().parent.parent
PCSX2_PATHS = ("pcsx2/GS", "common/", "bin/resources/shaders/dx11", "bin/resources/shaders/common")


def version_used(folder):
    origin = (ROOT / "third_party" / folder / "ORIGIN.txt").read_text()
    return re.search(r"[0-9a-f]{40}", origin).group(0)


def compare(repo, base):
    request = urllib.request.Request(f"https://api.github.com/repos/{repo}/compare/{base}...HEAD",
                                     headers={"User-Agent": "update-check", "Accept": "application/vnd.github+json"})
    with urllib.request.urlopen(request, timeout=60, context=SECURE) as reply:
        return json.load(reply)


def report(name, repo, base, paths=None):
    result = compare(repo, base)
    commits, files = result["commits"], [f["filename"] for f in result.get("files", [])]
    if not commits:
        print(f"{name}: up to date ({base[:7]})")
        return
    print(f"{name}: {result['total_commits']} new commit(s) since {base[:7]}")
    if paths is not None:
        files = [f for f in files if f.startswith(paths)]
        if not files:
            print("  none of them touches the parts used here")
            return
    for commit in commits:
        print(f"  {commit['sha'][:7]} {commit['commit']['message'].splitlines()[0]}")
    print("  files: " + ", ".join(files[:40]) + (" ..." if len(files) > 40 else ""))


if __name__ == "__main__":
    report("PS2Recomp", "ran-j/PS2Recomp", version_used("PS2Recomp"))
    report("PCSX2", "pcsx2/pcsx2", version_used("pcsx2"), PCSX2_PATHS)
