"""Makes, checks and signs the description of the zip that the in-app updater downloads (issue #82).

  manifest <release-files> <version>  Describes the version's Windows zip in update_manifest.json beside it.
  check <release-files> <version>     Checks the zip against the description and prints it as Markdown.
  sign <manifest> <signature>         Signs with the PEM private key in UPDATE_SIGNING_KEY.

"check" and "sign" run in sign.yml, always from main. They treat the release files as untrusted data.
Needs nothing but Python, and OpenSSL for "sign".
"""
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys

MANIFEST_NAME = "update_manifest.json"
KEYS_HEADER = pathlib.Path(__file__).resolve().parent.parent / "src" / "update_keys.h"
PACKAGE_MAX_SIZE = 256 * 1024 * 1024  # As in update.h.
COORDINATE_SIZE = 32  # ECDSA P-256


def describe_package(folder, version):
    path = folder / f"capture-viewer-{version}-windows-x64.zip"
    if path.is_symlink() or not path.is_file() or not 0 < path.stat().st_size <= PACKAGE_MAX_SIZE:
        sys.exit(f"{path.name} is missing or too large")
    data = path.read_bytes()
    package = {"name": path.name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    return {"format": 1, "version": version, "package": package}


def make_manifest(release_folder, version):
    folder = pathlib.Path(release_folder)
    text = json.dumps(describe_package(folder, version), indent=1) + "\n"
    (folder / MANIFEST_NAME).write_bytes(text.encode("ascii"))


def check_manifest(release_folder, version):
    folder = pathlib.Path(release_folder)
    expected = describe_package(folder, version)
    if json.loads((folder / MANIFEST_NAME).read_text("ascii")) != expected:
        sys.exit(f"{MANIFEST_NAME} does not describe version {version} and its zip")
    package = expected["package"]
    print("| File | Bytes | SHA-256 |\n| --- | ---: | --- |")
    print(f"| {package['name']} | {package['size']} | `{package['sha256']}` |")


def openssl(arguments, key):
    # The key goes through a pipe, so it is never on disk or in an argument.
    result = subprocess.run(["openssl", *arguments], input=key, capture_output=True, check=False)
    if result.returncode != 0:
        sys.exit("OpenSSL could not use UPDATE_SIGNING_KEY")
    return result.stdout


def raw_signature(der):
    """SEQUENCE { INTEGER r, INTEGER s } to r then s at a fixed size, the form Windows checks."""
    values = []
    position = 2
    for _ in range(2):
        length = der[position + 1]
        values.append(int.from_bytes(der[position + 2 : position + 2 + length], "big"))
        position += 2 + length
    return b"".join(value.to_bytes(COORDINATE_SIZE, "big") for value in values)


def trusted_keys():
    data = bytes(int(value, 16) for value in re.findall(r"\b0x([0-9A-Fa-f]{2})\b", KEYS_HEADER.read_text("utf-8")))
    return [data[start : start + 2 * COORDINATE_SIZE] for start in range(0, len(data), 2 * COORDINATE_SIZE)]


def sign_manifest(manifest_path, signature_path):
    key = os.environ["UPDATE_SIGNING_KEY"].encode("ascii")
    public_key = openssl(["pkey", "-in", "/dev/stdin", "-pubout", "-outform", "DER"], key)[-2 * COORDINATE_SIZE :]
    if public_key not in trusted_keys():
        sys.exit(f"The app does not trust this key: its public key is not in {KEYS_HEADER.name}")
    signature = raw_signature(openssl(["dgst", "-sha256", "-sign", "/dev/stdin", manifest_path], key))
    pathlib.Path(signature_path).write_bytes(signature)
    print(f"Signed {manifest_path}")


if __name__ == "__main__":
    COMMANDS = {"manifest": (make_manifest, 2), "check": (check_manifest, 2), "sign": (sign_manifest, 2)}
    command, argument_count = COMMANDS.get(sys.argv[1] if len(sys.argv) > 1 else "", (None, 0))
    if command is None or len(sys.argv) != argument_count + 2:
        sys.exit(__doc__)
    command(*sys.argv[2:])
