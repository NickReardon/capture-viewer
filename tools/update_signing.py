"""Makes, checks and signs the file list that the in-app updater downloads (issue #82).

  manifest <release-files> <app-folder> <version>  Copies the app's files to the release files and lists them.
  check <release-files> <version>                  Checks the listed files and prints them as Markdown.
  sign <manifest> <signature>                      Signs with the PEM private key in UPDATE_SIGNING_KEY.

"check" and "sign" run in sign.yml, always from main. They treat the release files as untrusted data.
Needs nothing but Python, and OpenSSL for "sign".
"""
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys

MANIFEST_NAME = "update_manifest.json"
KEYS_HEADER = pathlib.Path(__file__).resolve().parent.parent / "src" / "update_keys.h"
FILE_NAME = re.compile(r"[A-Za-z0-9_-][A-Za-z0-9._-]{0,62}")
FILE_MAX_COUNT = 128
FILE_MAX_SIZE = 256 * 1024 * 1024
COORDINATE_SIZE = 32  # ECDSA P-256


def describe(path):
    data = path.read_bytes()
    return {"name": path.name, "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}


def make_manifest(release_folder, app_folder, version):
    files = []
    for path in sorted(pathlib.Path(app_folder).iterdir()):
        if not path.is_file() or not FILE_NAME.fullmatch(path.name):
            sys.exit(f"An update cannot download {path.name!r}: it must be a file with a plain name")
        if (pathlib.Path(release_folder) / path.name).exists():
            sys.exit(f"Two release files are named {path.name}")
        shutil.copyfile(path, pathlib.Path(release_folder) / path.name)
        files.append(describe(path))
    text = json.dumps({"format": 1, "version": version, "files": files}, indent=1) + "\n"
    (pathlib.Path(release_folder) / MANIFEST_NAME).write_bytes(text.encode("ascii"))
    check_manifest(release_folder, version)


def check_manifest(release_folder, version):
    folder = pathlib.Path(release_folder)
    manifest = json.loads((folder / MANIFEST_NAME).read_text("ascii"))
    files = manifest["files"]
    names = [file["name"] for file in files]
    if manifest.keys() != {"format", "version", "files"} or manifest["format"] != 1 or manifest["version"] != version:
        sys.exit(f"{MANIFEST_NAME} is not a format 1 file list for version {version}")
    if not 0 < len(files) <= FILE_MAX_COUNT or "capture_viewer.exe" not in names:
        sys.exit("The file list is too long or has no app in it")
    if not all(isinstance(name, str) and FILE_NAME.fullmatch(name) for name in names):
        sys.exit("The file list has a name that is not a plain file name")
    if len({name.lower() for name in names}) != len(names):
        sys.exit("The file list names a file twice")
    for file in files:
        path = folder / file["name"]
        if path.is_symlink() or not path.is_file() or path.stat().st_size > FILE_MAX_SIZE or describe(path) != file:
            sys.exit(f"{file['name']} is missing, too large or differs from the file list")
    print("| File | Bytes | SHA-256 |\n| --- | ---: | --- |")
    for file in files:
        print(f"| {file['name']} | {file['size']} | `{file['sha256']}` |")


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
    COMMANDS = {"manifest": (make_manifest, 3), "check": (check_manifest, 2), "sign": (sign_manifest, 2)}
    command, argument_count = COMMANDS.get(sys.argv[1] if len(sys.argv) > 1 else "", (None, 0))
    if command is None or len(sys.argv) != argument_count + 2:
        sys.exit(__doc__)
    command(*sys.argv[2:])
