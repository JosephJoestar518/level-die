"""Checks that git holds only source code, build scripts and documentation: no game data, programs, pictures or private details.

    python -I tools/audit_repo.py            every tracked file
    python -I tools/audit_repo.py --staged   what is about to be committed (the pre-commit hook)
    python -I tools/audit_repo.py --history  every file any commit ever added, and who the commits name

Exit code 1 when something has to be looked at.
"""
import argparse
import re
import subprocess
import sys

SOURCE = re.compile(r"\.(c|cc|cpp|h|hpp|inl|inc|fx|glsl|hlsl|py|ps1|cmd|sh|lua|java|cmake|rc|in|md|txt|toml|csv|json|ini|yml|yaml)$", re.I)
PLAIN = re.compile(r"(^|/)(LICENSE[^/]*|COPYRIGHT|COPYING[^/]*|README|\.gitignore|\.gitattributes|pre-commit|[^/]*-copyright)$"
                   r"|^tools/gamekit/include/(array|bit|cmath|cstddef|cstdint|cstring|limits|stdexcept)$")  # C++ headers have no extension
GAME = re.compile(r"\.(iso|bin|img|cue|chd|cso|gz|7z|zip|rar|rom|sfc|smc|z64|n64|v64|gba|nds|gcm|rvz|elf|irx|ims|rel|afs|sfd|adx|ahx|pss|vag|"
                  r"tm2|ps2|max|psu|state|dds|exe|dll|lib|obj|wav|mp3|ogg)$|(^|/)S[CL][UE]S_", re.I)
PICTURE = re.compile(r"\.(png|jpe?g|bmp|webp|ico|gif)$", re.I)
SCREENSHOT = re.compile(r"docs/media/(\w+\.jpg|icon\.png)")  # the icon, and the project page's few pictures of the program running
ALLOWED = {"thirdparty/pcsx2-gs/resources/fonts/Roboto-Regular.ttf": "the Roboto font (Apache-2.0), its license beside it"}
PRIVATE = re.compile(rb"C:[\\/]+Users[\\/]+(?!you\b|<)\w+", re.I)


def git(*args):
    return subprocess.run(["git", *args], capture_output=True, check=True).stdout


def staged_contents(paths):
    """The contents git holds for each path (its index), through one git process."""
    batch = subprocess.run(["git", "cat-file", "--batch"], input="".join(f":{p}\n" for p in paths).encode(), capture_output=True, check=True).stdout
    at = 0
    for path in paths:
        end = batch.index(b"\n", at)
        size = int(batch[at:end].split()[-1])
        yield path, batch[end + 1:end + 1 + size]
        at = end + 1 + size + 1


def judge(path, data):
    """Why a file does not belong, or None."""
    if path in ALLOWED or SCREENSHOT.fullmatch(path):
        return None
    if GAME.search(path):
        return "a disc image, game file or program by its name"
    if PICTURE.search(path):
        return "a picture"
    if data is not None:
        if b"\0" in data[:65536]:
            return "a binary file"
        if not path.startswith("thirdparty/") and PRIVATE.search(data):
            return "names a private folder (C:\\Users\\...)"
    if not (SOURCE.search(path) or PLAIN.search(path)):
        return "an unknown kind of file"
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--staged", action="store_true")
    parser.add_argument("--history", action="store_true")
    args = parser.parse_args()
    bad = []
    if args.history:
        paths = sorted({p for p in git("log", "--all", "--diff-filter=A", "--name-only", "--format=", "-z").decode("utf-8", "replace").split("\0") if p.strip()})
        bad = [(p.strip(), why) for p in paths if (why := judge(p.strip(), None))]
        print(f"{len(paths)} files in all of history")
        for line in sorted(set(git("log", "--all", "--format=%an <%ae>").decode("utf-8", "replace").splitlines())):
            print("  commits name:", line)
    else:
        listing = git("diff", "--cached", "--name-only", "--diff-filter=ACMR", "-z") if args.staged else git("ls-files", "-z")
        paths = [p for p in listing.decode("utf-8", "replace").split("\0") if p]
        for path, data in staged_contents(paths):
            why = judge(path, data)
            if why:
                bad.append((path, why))
        kinds = {}
        for path in paths:
            kind = "third-party source" if path.startswith("thirdparty/") else "documentation" if re.search(r"\.(md)$|LICENSE", path) else "source and build files"
            kinds[kind] = kinds.get(kind, 0) + 1
        print(f"{len(paths)} files: " + ", ".join(f"{n} {kind}" for kind, n in sorted(kinds.items())))
    for path, why in bad:
        print(f"  LOOK AT: {path}: {why}")
    print("nothing found" if not bad else f"{len(bad)} to look at")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
