"""Read-only doki signing inventory check and arguments for Android releasetools."""
import argparse
from pathlib import Path
import shlex
import zipfile

from vault import ROLES

SECURITY = "build/make/target/product/security"
VENDOR_SPL = "2025-12-01"


def metadata(archive, filename):
    records = {}
    for line in archive.read("META/" + filename).decode().splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        row = dict(token.split("=", 1) for token in shlex.split(line))
        name = row["name"]
        row.pop("partition", None)  # The same certificate can appear in multiple partitions.
        if name in records and row != records[name]:
            raise ValueError(f"Conflicting entries for {name}")
        records[name] = row
    return records


def check(archive):
    def require(path, prop, expected):
        values = [line.split("=", 1)[1] for line in archive.read(path).decode().splitlines()
                  if line.startswith(prop + "=")]
        if values != [expected]:
            raise ValueError(f"Expected {prop}={expected} in {path}, got {values}")

    require("SYSTEM/build.prop", "ro.product.system.device", "doki")
    require("VENDOR/build.prop", "ro.vendor.build.security_patch", VENDOR_SPL)
    require("META/misc_info.txt", "default_system_dev_certificate", SECURITY + "/testkey")
    apks = metadata(archive, "apkcerts.txt")
    apex = metadata(archive, "apexkeys.txt")
    expected = {stem + ".apex" for stem in ROLES["apex"]}
    preserved = set(ROLES["presigned"])
    for name, row in apex.items():
        fields = ("public_key", "private_key", "container_certificate", "container_private_key")
        if name not in expected | preserved or any(
                (row[field] == "PRESIGNED") != (name in preserved) for field in fields):
            raise ValueError(f"Review APEX signing for {name}")
    mapped = set(ROLES["apks"]) | {SECURITY + "/" + key for key in
                                  (set(ROLES["base"]) - {"releasekey"}) | {"testkey", "devkey"}}
    installed = set()
    for path in archive.namelist():
        if path.split("/", 1)[0] not in {"SYSTEM", "SYSTEM_EXT", "PRODUCT", "VENDOR", "ODM"}:
            continue
        name = Path(path).name.removesuffix(".gz")
        if name.endswith((".apex", ".capex")) and name.replace(".capex", ".apex") not in apex:
            raise ValueError(f"Missing APEX metadata for {path}")
        if name.endswith(".apk"):
            installed.add(name)
            cert = apks.get(name, {}).get("certificate", "")
            if not cert and path.endswith(".apk.gz"):
                # Compressed proprietary GMS payloads accompany presigned stubs.
                stub = name.removesuffix(".apk") + "-Stub.apk"
                if apks.get(stub, {}).get("certificate") == "PRESIGNED":
                    cert = "PRESIGNED"
            if cert != "PRESIGNED" and cert.removesuffix(".x509.pem") not in mapped:
                raise ValueError(f"Review APK signing for {path} ({cert!r})")
    if not installed or not apex:
        raise ValueError("Empty package inventory")
    return len(installed), len(apex)


def signing_args(directory):
    """Call inside vault.keys() when signing locally with the matching Android tools."""
    args = ["-o", "-d", str(directory), "--package_key", str(directory / "releasekey")]
    for source, role in {SECURITY + "/nfc": "nfc", **ROLES["apks"]}.items():
        args.extend(["--key_mapping", f"{source}={directory / role}"])
    for stem in ROLES["apex"]:
        key = directory / "apex" / stem
        args.extend(["--extra_apks", f"{stem}.apex={key}",
                     "--extra_apex_payload_key", f"{stem}.apex={key}.pem"])
    for part in ROLES["avb"]:
        args.extend([f"--avb_{part}_key", str(directory / "avb" / (part + ".pem")),
                     f"--avb_{part}_algorithm", "SHA256_RSA2048"])
    return args


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("target_files", type=Path)
    args = parser.parse_args()
    with zipfile.ZipFile(args.target_files) as archive:
        apps, modules = check(archive)
        print(f"Checked doki vendor SPL, {apps} standalone APK names and {modules} APEX entries")
