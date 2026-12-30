from SCons.Script import DefaultEnvironment

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile
import urllib.request

from library_patches import apply_patches, patch_files


env = DefaultEnvironment()
PROJECT_DIR = Path(env["PROJECT_DIR"]).resolve()

LIBSMB2_COMMIT = "40a99d7c83c9cc0e85d94eb42fa462041abf1d0f"
LIBNFS_COMMIT = "5c48d277783073a1be5aa3ce8ff1ca9a690c20a0"


def fail(message):
    raise RuntimeError(f"file client generation failed: {message}")


def run(cmd, cwd=None):
    diagnostics = []
    result = run_completed(cmd, cwd=cwd, diagnostics=diagnostics)
    if result.returncode != 0:
        fail("command failed\n" + "\n".join(diagnostics))
    return result.stdout.strip()


def run_completed(cmd, cwd=None, diagnostics=None):
    details = [f"command: {subprocess.list2cmdline(cmd)}",
               f"cwd: {cwd or Path.cwd()}"]
    try:
        result = subprocess.run(cmd,
                                cwd=cwd,
                                text=True,
                                errors="replace",
                                stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
    except OSError as exc:
        fail("\n".join((diagnostics or []) + details +
                       [f"could not start command: {exc}"]))

    if diagnostics is not None:
        diagnostics.extend(details)
        diagnostics.extend([
            f"exit code: {result.returncode}",
            f"stdout:\n{result.stdout.strip() or '(empty)'}",
            f"stderr:\n{result.stderr.strip() or '(empty)'}",
        ])
    return result


def git_repo_available(path, diagnostics=None):
    if not path.is_dir():
        if diagnostics is not None:
            diagnostics.append(f"repository directory missing: {path}")
        return False

    result = run_completed(["git", "rev-parse", "--show-toplevel"],
                           cwd=path, diagnostics=diagnostics)
    if result.returncode != 0:
        return False

    actual = Path(result.stdout.strip()).resolve()
    expected = path.resolve()
    if actual != expected:
        if diagnostics is not None:
            diagnostics.append(
                f"repository root mismatch: expected {expected}, got {actual}")
        return False
    return True


def source_available(path):
    return (path / "include").is_dir() and (path / "lib").is_dir()


def hash_file(path, digest):
    digest.update(str(path.relative_to(PROJECT_DIR)).encode("utf-8"))
    digest.update(b"\0")
    digest.update(path.read_bytes())
    digest.update(b"\0")


def hash_tree(path):
    digest = hashlib.sha256()
    if not path.exists():
        return digest.hexdigest()
    for item in sorted(p for p in path.rglob("*") if p.is_file()):
        hash_file(item, digest)
    return digest.hexdigest()


def safe_extract_tar(tar, dst):
    dst_resolved = dst.resolve()
    for member in tar.getmembers():
        target = (dst / member.name).resolve()
        if not (target == dst_resolved or
                str(target).startswith(str(dst_resolved) + os.sep)):
            fail("archive contains unsafe path")
    tar.extractall(dst)


def fetch_upstream_archive(name, commit):
    archive_dir = PROJECT_DIR / ".pio" / "downloaded-libs" / f"{name}-{commit}"
    if source_available(archive_dir):
        return archive_dir

    url = f"https://github.com/sahlberg/{name}/archive/{commit}.tar.gz"
    archive_dir.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp_text:
        tmp = Path(tmp_text)
        archive = tmp / f"{name}.tar.gz"
        try:
            with urllib.request.urlopen(url, timeout=60) as response:
                archive.write_bytes(response.read())
        except Exception as exc:
            fail(f"third_party/{name} source is missing and upstream download "
                 f"failed: {exc}")
        with tarfile.open(archive, "r:gz") as tar:
            safe_extract_tar(tar, tmp)

        roots = [p for p in tmp.iterdir() if source_available(p)]
        if len(roots) != 1:
            fail(f"{name} archive did not contain expected source tree")
        if archive_dir.exists():
            shutil.rmtree(archive_dir)
        shutil.copytree(roots[0], archive_dir)
    return archive_dir


def submodule_revision(path):
    if run(["git", "status", "--porcelain", "--untracked-files=normal"], cwd=path):
        fail(f"{path.relative_to(PROJECT_DIR).as_posix()} has local changes")
    return run(["git", "rev-parse", "HEAD"], cwd=path)


def upstream(name, commit):
    relative = f"third_party/{name}"
    path = PROJECT_DIR / relative
    revision = None
    if git_repo_available(path):
        revision = submodule_revision(path)
    elif source_available(path):
        return path, f"tree:{hash_tree(path)}"
    elif not git_repo_available(PROJECT_DIR):
        path = fetch_upstream_archive(name, commit)
        return path, f"archive:{commit}:{hash_tree(path)}"

    if revision != commit:
        # Submodule update checks out the gitlink in the parent index.
        indexed = run(["git", "rev-parse", "--verify", f":{relative}"], cwd=PROJECT_DIR)
        if indexed != commit:
            fail(f"{relative} is pinned to {indexed} in the Git index, expected {commit}")

        diagnostics = []
        result = run_completed(
            ["git", "submodule", "update", "--init", "--checkout", "--", relative],
            cwd=PROJECT_DIR, diagnostics=diagnostics)
        if result.returncode or not git_repo_available(path, diagnostics):
            fail(f"{relative} update failed\n" + "\n".join(diagnostics))

        revision = submodule_revision(path)
        if revision != commit:
            fail(f"{relative} is at {revision} after update, expected {commit}")

    return path, "git:" + revision


def materialize(name, commit, protocol_dirs=()):
    source, identity = upstream(name, commit)
    overlay = PROJECT_DIR / "third_party" / f"{name}-pio"
    patches = patch_files(PROJECT_DIR / "patches" / name)
    generated = PROJECT_DIR / ".pio" / "generated-libs" / name
    stamp = generated / ".aircannect-stamp"

    digest = hashlib.sha256()
    digest.update(identity.encode("utf-8"))
    digest.update(hash_tree(overlay).encode("utf-8"))
    for item in [PROJECT_DIR / "python" / "tools" / "generate_file_clients.py", *patches]:
        hash_file(item, digest)
    if stamp.exists() and stamp.read_text().strip() == digest.hexdigest():
        return

    if generated.exists():
        shutil.rmtree(generated)
    generated.mkdir(parents=True)
    for directory in ("include", "lib", *protocol_dirs):
        shutil.copytree(source / directory, generated / directory)

    for filename in ("COPYING", "LICENCE-LGPL-2.1.txt", "LICENCE-BSD.txt", "README"):
        if (source / filename).exists():
            shutil.copy2(source / filename, generated / filename)

    shutil.copytree(overlay, generated, dirs_exist_ok=True)
    apply_patches(generated, patches)
    stamp.write_text(digest.hexdigest() + "\n")


materialize("libsmb2", LIBSMB2_COMMIT)
materialize("libnfs", LIBNFS_COMMIT, ("mount", "nfs", "nfs4", "portmap"))
