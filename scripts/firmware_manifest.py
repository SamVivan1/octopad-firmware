#!/usr/bin/env python3
"""Build and sign ``firmware.json``, or ``--verify`` a release directory.

The image is signed over ``version + "\\n" + image`` (the pad checks that during
OTA); ``firmware.json`` itself is signed with the same firmware key so an app
can trust the feed before it downloads the image. Verification uses only the
public key committed in ``octopad/firmware_public_key.h``, so it also catches
a CI secret that does not match it.
"""

import argparse
import base64
import datetime
import hashlib
import json
import os
import re
import sys

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_HEADER = os.path.join(ROOT, "octopad", "firmware_public_key.h")
SEMVER = re.compile(r"^\d+\.\d+\.\d+(-[0-9A-Za-z.-]+)?$")


def _read(path) -> bytes:
    with open(path, "rb") as handle:
        data = handle.read()
    if not data:
        raise SystemExit(f"empty file: {path}")
    return data


def _sign(key_path, data: bytes) -> bytes:
    key = serialization.load_pem_private_key(_read(key_path), None)
    return key.sign(data, ec.ECDSA(hashes.SHA256()))


def _public_key(header_path):
    with open(header_path, encoding="utf-8") as handle:
        der = bytes(int(value, 16) for value in re.findall(r"0x[0-9a-f]{2}", handle.read()))
    return serialization.load_der_public_key(der)


def build(args) -> None:
    if not SEMVER.match(args.version):
        raise SystemExit(f"not a version: {args.version}")
    if args.tag != "v" + args.version:
        raise SystemExit("the tag does not match the version")
    image = _read(args.firmware)
    if args.version.encode() + b"\x00" not in image:
        raise SystemExit("the firmware was not built with this version")
    name = f"octopad-{args.version}.bin"
    signature = _sign(args.key, args.version.encode() + b"\n" + image)
    repository = args.base_url.split("/releases/")[0]
    document = {
        "schema": 1,
        "channel": "stable",
        "key_id": args.key_id,
        "version": args.version,
        "released": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "notes_url": f"{repository}/releases/tag/{args.tag}",
        "firmware": {
            "url": f"{args.base_url}/{name}",
            "sha256": hashlib.sha256(image).hexdigest(),
            "size": len(image),
            "version": args.version,
            "min_app": args.min_app or args.version,
            "key_id": args.key_id,
            "signature": base64.b64encode(signature).decode(),
        },
    }
    body = (json.dumps(document, sort_keys=True, separators=(",", ":")) + "\n").encode()
    os.makedirs(args.out, exist_ok=True)
    for file, data in ((name, image), ("firmware.json", body),
                       ("firmware.json.sig", _sign(args.key, body))):
        with open(os.path.join(args.out, file), "wb") as handle:
            handle.write(data)


def verify(folder, header_path) -> None:
    public = _public_key(header_path)
    body = _read(os.path.join(folder, "firmware.json"))
    public.verify(_read(os.path.join(folder, "firmware.json.sig")), body,
                  ec.ECDSA(hashes.SHA256()))
    firmware = json.loads(body)["firmware"]
    image = _read(os.path.join(folder, os.path.basename(firmware["url"])))
    if len(image) != firmware["size"] or hashlib.sha256(image).hexdigest() != firmware["sha256"]:
        raise SystemExit("the image does not match the manifest")
    public.verify(base64.b64decode(firmware["signature"]),
                  firmware["version"].encode() + b"\n" + image, ec.ECDSA(hashes.SHA256()))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify", metavar="DIR")
    parser.add_argument("--public-key-header", default=DEFAULT_HEADER)
    for name in ("version", "tag", "base-url", "firmware", "key", "out", "min-app"):
        parser.add_argument("--" + name)
    parser.add_argument("--key-id", default="fw-2026")
    args = parser.parse_args()

    if args.verify:
        try:
            verify(args.verify, args.public_key_header)
        except Exception as exc:  # noqa: BLE001
            print(f"verification failed: {type(exc).__name__}: {exc}", file=sys.stderr)
            return 1
        print("release verified")
        return 0
    missing = [name for name in ("version", "tag", "base_url", "firmware", "key", "out")
               if getattr(args, name) is None]
    if missing:
        parser.error("missing: " + ", ".join(missing))
    build(args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
