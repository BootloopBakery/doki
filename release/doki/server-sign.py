"""Run on the build host with temporary private keys supplied in a private tmpfs."""
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import zipfile

from target_files import check, signing_args

work = Path(__file__).resolve().parent
tree = Path.home() / "evox"
host = tree / "out/host/linux-x86"
keys = Path(sys.argv[1]).resolve()
source = next((tree / "out/target/product/doki/obj/PACKAGING/target_files_intermediates").glob("*.zip"))
signed = work / "doki-reocat-v1-target-files.zip"
ota = work / "EvolutionX-17.0-doki-reocat-v1.zip"
os.chdir(tree)
os.environ["PATH"] = str(host / "bin") + ":" + os.environ["PATH"]
os.environ["LD_LIBRARY_PATH"] = str(host / "lib64")
os.environ["ANDROID_HOST_OUT"] = str(host)
os.environ["TMPDIR"] = str(keys.parent / "tmp")
Path(os.environ["TMPDIR"]).mkdir(mode=0o700, exist_ok=True)
os.environ["JAVA_TOOL_OPTIONS"] = "-XX:ActiveProcessorCount=4"
with zipfile.ZipFile(source) as archive:
    print("Preflight:", check(archive), flush=True)
subprocess.run([str(host / "bin/sign_target_files_apks"), "--threads", "4",
                *signing_args(keys), str(source), str(signed)], check=True)
subprocess.run([str(host / "bin/ota_from_target_files"), "-k", str(keys / "releasekey"),
                str(signed), str(ota)], check=True)
with zipfile.ZipFile(signed) as archive:
    print("Signed tags:", [s for s in archive.read("SYSTEM/build.prop").decode().splitlines()
                           if s.startswith("ro.build.tags=")], flush=True)
    print("Vendor patch:", [s for s in archive.read("VENDOR/build.prop").decode().splitlines()
                           if s.startswith("ro.vendor.build.security_patch=")], flush=True)
    for member in archive.namelist():
        if not member.startswith("IMAGES/") or not member.endswith(".img"):
            continue
        image = keys.parent / Path(member).name
        with archive.open(member) as src, image.open("wb") as dst:
            import shutil
            shutil.copyfileobj(src, dst)
    for part in ("vbmeta", "boot", "vbmeta_system", "vbmeta_vendor"):
        image = keys.parent / (part + ".img")
        subprocess.run([str(host / "bin/avbtool"), "verify_image", "--image", str(image),
                        "--key", str(keys / "avb" / (part + ".pem"))], check=True)
with ota.open("rb") as stream:
    digest = hashlib.file_digest(stream, "sha256").hexdigest()
(work / (ota.name + ".sha256")).write_text(f"{digest}  {ota.name}\n")
print("Signed OTA SHA-256:", digest, flush=True)
