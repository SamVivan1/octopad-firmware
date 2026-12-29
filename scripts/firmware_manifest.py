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


def trim_merged_image(merged: bytes, app: bytes) -> bytes:
    """Validate and trim trailing 0xFF padding from an ESP32-C3 merged image."""
    min_len = 0x10000 + len(app)
    if len(merged) < min_len:
        raise SystemExit(
            f"merged image is too small ({len(merged)} bytes; expected at least {min_len})"
        )
    if merged[0] != 0xE9:
        raise SystemExit("merged image does not start with an ESP32 bootloader header (0xE9)")
    if merged[0x10000:min_len] != app:
        raise SystemExit("merged image payload at 0x10000 does not match the firmware image")
    end = len(merged)
    while end > min_len and merged[end - 1] == 0xFF:
        end -= 1
    aligned = min(len(merged), ((end + 4095) // 4096) * 4096)
    return merged[:aligned]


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
    merged_out = None
    if args.merged:
        merged_name = f"octopad-{args.version}-merged.bin"
        merged_bytes = trim_merged_image(_read(args.merged), image)
        document["factory"] = {
            "url": f"{args.base_url}/{merged_name}",
            "sha256": hashlib.sha256(merged_bytes).hexdigest(),
            "size": len(merged_bytes),
            "address": 0,
        }
        merged_out = (merged_name, merged_bytes)
    body = (json.dumps(document, sort_keys=True, separators=(",", ":")) + "\n").encode()
    os.makedirs(args.out, exist_ok=True)
    outputs = [(name, image), ("firmware.json", body), ("firmware.json.sig", _sign(args.key, body))]
    if merged_out is not None:
        outputs.append(merged_out)
    for file, data in outputs:
        with open(os.path.join(args.out, file), "wb") as handle:
            handle.write(data)


def verify(folder, header_path) -> None:
    public = _public_key(header_path)
    body = _read(os.path.join(folder, "firmware.json"))
    public.verify(_read(os.path.join(folder, "firmware.json.sig")), body,
                  ec.ECDSA(hashes.SHA256()))
    document = json.loads(body)
    firmware = document["firmware"]
    image = _read(os.path.join(folder, os.path.basename(firmware["url"])))
    if len(image) != firmware["size"] or hashlib.sha256(image).hexdigest() != firmware["sha256"]:
        raise SystemExit("the image does not match the manifest")
    public.verify(base64.b64decode(firmware["signature"]),
                  firmware["version"].encode() + b"\n" + image, ec.ECDSA(hashes.SHA256()))
    factory = document.get("factory")
    if factory is not None:
        merged = _read(os.path.join(folder, os.path.basename(factory["url"])))
        if len(merged) != factory["size"] or hashlib.sha256(merged).hexdigest() != factory["sha256"]:
            raise SystemExit("the factory merged image does not match the manifest")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify", metavar="DIR")
    parser.add_argument("--public-key-header", default=DEFAULT_HEADER)
    for name in ("version", "tag", "base-url", "firmware", "key", "out", "min-app", "merged"):
        parser.add_argument("--" + name)
    parser.add_argument("--key-id", default="fw-2027")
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
