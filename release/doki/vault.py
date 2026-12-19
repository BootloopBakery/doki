"""Private signing material belongs in the local login keyring and encrypted archive."""
import contextlib
import getpass
import hashlib
import io
import json
import os
from pathlib import Path
import resource
import subprocess
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent
ROLES = json.loads((ROOT / "roles.json").read_text())
ID = "reocat-v1"
VAULT = Path.home() / ".local/share/doki-signing" / ID
ARCHIVE = VAULT / "keys.tar.gpg"
LABEL = "Doki release signing / reocat-v1"
RUNTIME = Path("/run/user") / str(os.getuid())


def lock_down():
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    if ROLES["id"] != ID or RUNTIME.stat().st_uid != os.getuid() or RUNTIME.stat().st_mode & 0o077:
        raise RuntimeError("Check vault ID and private runtime directory")
    if subprocess.check_output(["stat", "-f", "-c", "%T", RUNTIME]).strip() != b"tmpfs":
        raise RuntimeError("Private runtime directory must be on tmpfs")


def password():
    import gi
    gi.require_version("Secret", "1")
    from gi.repository import Secret
    schema = Secret.Schema.new("local.doki.Signing", Secret.SchemaFlags.NONE,
                               {"vault": Secret.SchemaAttributeType.STRING})
    attrs = {"vault": ID}
    value = Secret.password_lookup_sync(schema, attrs, None)
    if not value:
        raise RuntimeError("Unlock the login keyring or use the offline backup")
    return value


def gpg(path, phrase, output=None):
    with tempfile.TemporaryDirectory(dir=RUNTIME) as home:
        cmd = ["/usr/bin/gpg", "--no-options", "--homedir", home, "--batch", "--no-tty",
               "--pinentry-mode", "loopback", "--no-symkey-cache", "--passphrase-fd", "0"]
        if output is None:
            cmd += ["--decrypt", path]
        else:
            cmd += ["--cipher-algo", "AES256", "--output", output, "--symmetric", path]
        return subprocess.check_output(cmd, input=(phrase + "\n").encode())


def local_archive():
    if ARCHIVE.stat().st_uid != os.getuid() or ARCHIVE.stat().st_mode & 0o077:
        raise RuntimeError("Check archive owner and permissions")
    if hashlib.sha256(ARCHIVE.read_bytes()).hexdigest() != (VAULT / "SHA256SUMS").read_text().split()[0]:
        raise ValueError("Check the encrypted archive checksum")
    return gpg(ARCHIVE, password())


@contextlib.contextmanager
def keys(offline=None):
    lock_down()
    if offline is None:
        contents = local_archive()
    else:
        contents = gpg(Path(offline).resolve(), getpass.getpass("Offline backup passphrase: "))
    with tempfile.TemporaryDirectory(dir=RUNTIME, prefix="doki-sign-") as directory:
        path = Path(directory)
        with tarfile.open(fileobj=io.BytesIO(contents)) as tf:
            if any(not entry.isfile() for entry in tf):
                raise ValueError("Unexpected archive member")
            tf.extractall(path, filter="data")
        del contents
        if (path / "roles.json").read_bytes() != (ROOT / "roles.json").read_bytes():
            raise ValueError("Signing roles differ from the sealed key inventory")
        yield path


def backup(destination):
    lock_down()
    dest = Path(destination).resolve()
    if dest.exists():
        raise FileExistsError(dest)
    phrase = getpass.getpass("Independent offline backup passphrase: ")
    if len(phrase) < 20 or phrase != getpass.getpass("Repeat backup passphrase: "):
        raise SystemExit("Use a unique passphrase of at least 20 characters and repeat it exactly")
    with tempfile.TemporaryDirectory(dir=RUNTIME) as tmp:
        plain = Path(tmp) / "keys.tar"
        plain.write_bytes(local_archive())
        gpg(plain, phrase, dest)
        if gpg(dest, phrase) != plain.read_bytes():
            raise RuntimeError("Offline backup failed verification")
        print("Verified backup SHA-256", hashlib.sha256(dest.read_bytes()).hexdigest())


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="Create an independently encrypted offline backup")
    parser.add_argument("destination", type=Path)
    backup(parser.parse_args().destination)
