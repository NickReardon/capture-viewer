"""Signs the Windows executable that the in-app updater downloads (issue #82).

  describe <executable> <version>            Prints the line that is signed for it.
  sign <line-file> <signature>               Signs the line with the PEM private key in UPDATE_SIGNING_KEY.
  attach <executable> <version> <signature>  Checks the signature and adds it to the end of the executable.

Windows ignores what follows an executable's own data. install_verify_exe in src/install.c is the other side.
All of it runs in sign.yml, always from main, and treats the executable as untrusted data.
Needs nothing but Python, and OpenSSL for "sign" and "attach".
"""
import hashlib
import os
import pathlib
import re
import subprocess
import sys
import tempfile

KEYS_HEADER = pathlib.Path(__file__).resolve().parent.parent / "src" / "update_keys.h"
DOWNLOAD_CAPACITY = 64 * 1024 * 1024  # As in install.h.
COORDINATE_SIZE = 32  # ECDSA P-256
SIGNATURE_SIZE = 2 * COORDINATE_SIZE
# DER for "an elliptic curve public key on P-256, uncompressed", which x and y follow.
PUBLIC_KEY_PREFIX = bytes.fromhex("3059301306072a8648ce3d020106082a8648ce3d03010703420004")


def read_executable(path):
    path = pathlib.Path(path)
    if path.is_symlink() or not path.is_file() or path.stat().st_size + SIGNATURE_SIZE >= DOWNLOAD_CAPACITY:
        sys.exit(f"{path.name} is missing or too large")
    data = path.read_bytes()
    if data[:2] != b"MZ":
        sys.exit(f"{path.name} is not a Windows executable")
    return data


def signed_line(data, version):
    return f"{hashlib.sha256(data).hexdigest()}  capture_viewer.exe {version}\n"


def describe(path, version):
    print(signed_line(read_executable(path), version), end="")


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


def der_signature(raw):
    """The reverse of raw_signature, for OpenSSL. Every length fits in one byte."""
    numbers = b""
    for start in (0, COORDINATE_SIZE):
        value = int.from_bytes(raw[start : start + COORDINATE_SIZE], "big")
        # One more bit than the value needs, because the numbers are signed.
        data = value.to_bytes(value.bit_length() // 8 + 1, "big")
        numbers += bytes([2, len(data)]) + data
    return bytes([0x30, len(numbers)]) + numbers


def trusted_keys():
    data = bytes(int(value, 16) for value in re.findall(r"\b0x([0-9A-Fa-f]{2})\b", KEYS_HEADER.read_text("utf-8")))
    return [data[start : start + SIGNATURE_SIZE] for start in range(0, len(data), SIGNATURE_SIZE)]


def sign(line_path, signature_path):
    key = os.environ["UPDATE_SIGNING_KEY"].encode("ascii")
    public_key = openssl(["pkey", "-in", "/dev/stdin", "-pubout", "-outform", "DER"], key)[-SIGNATURE_SIZE:]
    if public_key not in trusted_keys():
        sys.exit(f"The app does not trust this key: its public key is not in {KEYS_HEADER.name}")
    signature = raw_signature(openssl(["dgst", "-sha256", "-sign", "/dev/stdin", line_path], key))
    pathlib.Path(signature_path).write_bytes(signature)
    print(f"Signed: {pathlib.Path(line_path).read_text('ascii').strip()}")


def is_trusted(line, signature):
    with tempfile.TemporaryDirectory() as folder:
        signature_path = pathlib.Path(folder, "signature")
        signature_path.write_bytes(der_signature(signature))
        for number, key in enumerate(trusted_keys()):
            key_path = pathlib.Path(folder, f"key{number}")
            key_path.write_bytes(PUBLIC_KEY_PREFIX + key)
            command = ["openssl", "dgst", "-sha256", "-verify", key_path, "-keyform", "DER", "-signature", signature_path]
            if subprocess.run(command, input=line, capture_output=True, check=False).returncode == 0:
                return True
    return False


def attach(path, version, signature_path):
    data = read_executable(path)
    signature = pathlib.Path(signature_path).read_bytes()
    if len(signature) != SIGNATURE_SIZE or not is_trusted(signed_line(data, version).encode("ascii"), signature):
        sys.exit("The signature is not valid for this executable and version")
    pathlib.Path(path).write_bytes(data + signature)
    print(f"Signed version {version}")


if __name__ == "__main__":
    COMMANDS = {"describe": (describe, 2), "sign": (sign, 2), "attach": (attach, 3)}
    command, argument_count = COMMANDS.get(sys.argv[1] if len(sys.argv) > 1 else "", (None, 0))
    if command is None or len(sys.argv) != argument_count + 2:
        sys.exit(__doc__)
    command(*sys.argv[2:])
