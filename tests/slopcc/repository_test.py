#!/usr/bin/env python3
"""Test this repository's own rules, those of settings.mk, in a copy of it.

repository_test.py              make repository-test
repository_test.py SLOPLIBC     make repository-library-test: SLOPLIBC is a directory with the
                                source of sloplibc, as its release has it

The first builds the release, and then checks that

  - only scripts/make-slopcc-packages.py decides which version a release has
  - a changed build rule makes the tools of the release again
  - the files of slophello are those that slophello.sums pins
  - the copy of sloplibc follows the SDK, git ignores it and `make clean` deletes it, and slophello's files too

The second pins SLOPLIBC in a sloplibc.lock: then slopcc must be compiled and linked with that one.
Until slopcc had its own repository, split-test.py in Slopinux/slopinux tested all this.

BUILD, MAKE, CC, LD and PYTHON are those of the make that runs this.
"""
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tomllib

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ["BUILD"]).resolve()
checks = 0


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        raise SystemExit(f"repository-test: FAIL: {what}")


def git(directory, *args):
    return subprocess.run(["git", *args], cwd=directory, check=True, text=True,
                          stdout=subprocess.PIPE).stdout


def make(out, *args, **variables):
    """Its status and output. It gets nothing from the make that runs this but the tools."""
    kept = {name: os.environ[name] for name in ("PATH", "HOME", "TMPDIR") if name in os.environ}
    tools = [f"{name}={os.environ[name]}" for name in ("CC", "LD", "PYTHON")]
    result = subprocess.run([os.environ["MAKE"], "--no-print-directory", *tools, *args], cwd=out,
                            env={**kept, "LC_ALL": "C", **variables}, text=True,
                            errors="replace", stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return result.returncode, result.stdout


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def contents(top):
    return {path.relative_to(top).as_posix(): (path.stat().st_mode, path.read_bytes())
            for path in top.rglob("*") if path.is_file()}


def copy(name):
    """A repository with the files that are here now, and the SDK's archive, if it is here."""
    out = BUILD / "test" / name
    shutil.rmtree(out, ignore_errors=True)
    for path in git(ROOT, "ls-files", "-z", "--cached", "--others",
                    "--exclude-standard").split("\0"):
        if path and (ROOT / path).exists():
            (out / path).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / path, out / path)
    git(out, "init", "--quiet")
    git(out, "add", "--all")
    git(out, "-c", "user.name=Test", "-c", "user.email=test@example.invalid", "commit", "--quiet",
        "--message", "The working tree")
    archive = (ROOT / "sdk.lock").read_text().split()[1].rpartition("/")[2]
    if (ROOT / "build" / archive).exists():
        (out / "build").mkdir()
        shutil.copy2(ROOT / "build" / archive, out / "build")
    if (ROOT / "slophello").exists():
        shutil.copytree(ROOT / "slophello", out / "slophello")
    return out


def test_version(out):
    """SLOPCC_VERSION, by which the trial gets its 0.0.0, changes nothing
    (Slopinux/slopinux#552)."""
    release = out / "build/release"
    status, output = make(out, "-j4", "release")
    check(status == 0, f"make release: {output}")
    good = contents(release)
    version = tomllib.loads((release / "slopcc/tree/package.toml").read_text())[
        "package"]["version"]

    def again(*args, **variables):
        for name in ("release", "previous", "slopcc-packages", "previous-packages"):
            shutil.rmtree(out / "build" / name, ignore_errors=True)
        return make(out, f"VERSION={version}", *args, **variables)

    other = "SLOPCC_VERSION=0.1.99"
    for args, variables in (((), {"SLOPCC_VERSION": "0.1.99"}), ((other,), {}),
                            (("-e",), {"SLOPCC_VERSION": "0.1.99"})):
        status, output = again("release", *args, **variables)
        check(status == 0 and "updated from 0.0.0 and rolled back" in output
              and contents(release) == good,
              f"{args} and {variables} change the release {version}: {output}")
    status, output = again("release", "VERSION=0.1.99", "RELEASE_VERSION=0.1.99")
    check(status != 0 and f"but this is version {version}" in output and not release.exists(),
          f"RELEASE_VERSION is not that of the script: {output}")
    # Packages made before with another version are noticed in what is released.
    status, output = again("slopcc-packages", "release", other)
    check(status != 0 and f"slopcc/tree/package.toml does not have version {version}" in output,
          f"a release of packages with another version: {output}")


def test_rules(out):
    """A change of the build rules gives new programs of the release, here only asked with -q."""
    built = f"{out}/build/slop-stage2-O0/.built"
    status, output = make(out, "-q", built)
    check(status == 0, f"after make release stage 2 is old: {output}")
    for name in ("Makefile", "settings.mk", "sdk/SHA256SUMS", "slopcc/vars.mk", "slopcc/rules.mk",
                 "sloplibc/objects.mk"):
        times = (out / name).stat()
        os.utime(out / name)
        status, output = make(out, "-q", built)
        check(status == 1, f"a newer {name} does not make stage 2 again: {output}")
        os.utime(out / name, ns=(times.st_atime_ns, times.st_mtime_ns))


def test_slophello(out):
    sums, source = out / "slophello.sums", out / "slophello/slophello.c"
    pinned, right = sums.read_text(), source.read_bytes()
    # curl without the network: the release has the recipe in another directory than the copy.
    tools = out / "build/tools"
    tools.mkdir()
    (tools / "curl").write_text(f"""#!/bin/sh
for url; do :; done
path=${{url#*/v*/}}
case $path in recipe/*) path=slophello/$path ;; esac
while [ "$1" != --output ]; do shift; done
echo "$path" >>"$FETCHED"
cp "{ROOT}/$path" "$2"
""")
    (tools / "curl").chmod(0o755)
    fetched = out / "build/fetched"
    variables = {"PATH": f"{tools}:{os.environ['PATH']}", "FETCHED": str(fetched)}
    source.write_bytes(right + b"/* changed */\n")
    status, output = make(out, "slophello-copy-test", **variables)
    check(status != 0 and not fetched.exists(), f"a changed copy of slophello passes: {output}")
    sums.write_text(pinned.replace(digest(ROOT / "slophello/slophello.c"), "0" * 64))
    status, output = make(out, "slophello-copy-test", **variables)
    check(status != 0 and "slophello-copy-test: PASS" not in output and fetched.exists(),
          f"another file than the pinned one is taken: {output}")
    sums.write_text(pinned)
    status, output = make(out, "slophello-copy-test", **variables)
    check(status == 0 and "slophello-copy-test: PASS" in output and source.read_bytes() == right,
          f"slophello's files are not fetched again: {output}")


def test_copy(out):
    listed, copied = out / "sdk/source/sloplibc/objects.mk", out / "sloplibc/objects.mk"
    sums, old, newer = out / "sdk/SHA256SUMS", digest(listed), "# a newer SDK\n"
    listed.write_text(listed.read_text() + newer)
    sums.write_text(sums.read_text().replace(old, digest(listed)))
    check(not copied.read_text().endswith(newer), "the copy is the SDK's own file")
    status, output = make(out, "sloplibc-copy-test")
    check(status == 0 and "sloplibc-copy-test: PASS" in output
          and copied.read_text().endswith(newer),
          f"the copy of sloplibc is old: {output}")
    check(git(out, "status", "--porcelain") == "", "git sees a generated file")
    status, output = make(out, "clean")
    check(status == 0 and not any((out / name).exists() for name in
                                 ("build", "sdk", "sloplibc", "slophello")),
          f"make clean left something: {output}")


def test_library(out, source):
    archive = out / "build/sloplibc-0.0.1.tar.gz"
    archive.parent.mkdir(exist_ok=True)
    with tarfile.open(archive, "w:gz") as tar:
        tar.add(source, "sloplibc", filter=lambda member:
                None if member.name.startswith("sloplibc/repository") else member)
    (out / "sloplibc.lock").write_text(
        f"{digest(archive)} https://sloplibc.invalid/{archive.name}\n")
    status, output = make(out, "sloplibc-copy-test")  # without -j the order is always the same
    with tarfile.open(archive) as tar:
        listed = {member.name for member in tar if member.isfile()}
    found = {path.relative_to(out).as_posix() for path in (out / "sloplibc").rglob("*")
             if path.is_file()} - {"sloplibc/.unpacked"}
    check(status == 0 and "sloplibc-copy-test: PASS" not in output and found == listed,
          f"sloplibc/ is not what the lock pins: {output}")
    status, output = make(out, "-j4", f"{out}/build/.audit-slopas")
    check(status == 0, f"slopcc with a sloplibc.lock: {output}")
    linked = re.findall(r"^LOAD (.+)$", (out / "build/bin/slopas.map").read_text(), re.M)
    check(f"{out}/build/lib/libsloplibc.a" in linked
          and not any(name.startswith(f"{out}/sdk/") for name in linked), f"slopas links {linked}")


def main():
    if os.geteuid() == 0:
        print("repository-test: SKIP: spam package, which make release runs, refuses root")
        return
    if len(sys.argv) == 2:
        out = copy("repository-library")
        test_library(out, Path(sys.argv[1]))
    else:
        out = copy("repository")
        test_version(out)
        test_rules(out)
        test_slophello(out)
        test_copy(out)
    shutil.rmtree(out)
    print(f"repository-test: PASS ({checks} checks)")


if __name__ == "__main__":
    main()
