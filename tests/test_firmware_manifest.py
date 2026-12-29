import json
import os
import subprocess
import sys

import pytest
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec

SCRIPT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                      "scripts", "firmware_manifest.py")


def run(*args):
    return subprocess.run([sys.executable, SCRIPT, *args], capture_output=True, text=True)


@pytest.fixture
def release(tmp_path):
    key = ec.generate_private_key(ec.SECP256R1())
    pem = tmp_path / "fw.key.pem"
    pem.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                      serialization.PrivateFormat.PKCS8,
                                      serialization.NoEncryption()))
    der = key.public_key().public_bytes(serialization.Encoding.DER,
                                        serialization.PublicFormat.SubjectPublicKeyInfo)
    header = tmp_path / "pub.h"
    header.write_text("{ " + ", ".join("0x%02x" % b for b in der) + " }")
    image = tmp_path / "octopad.ino.bin"
    image.write_bytes(b"\x00" * 64 + b"2.9.2\x00" + b"\xff" * 64)
    out = tmp_path / "dist"
    built = run("--version", "2.9.2", "--tag", "v2.9.2", "--base-url",
                "https://github.com/o/r/releases/download/v2.9.2", "--firmware", str(image),
                "--key", str(pem), "--out", str(out))
    assert built.returncode == 0, built.stderr
    return out, header


def test_a_built_release_verifies(release):
    out, header = release
    result = run("--verify", str(out), "--public-key-header", str(header))
    assert result.returncode == 0, result.stderr
    document = json.loads((out / "firmware.json").read_text())
    assert document["firmware"]["version"] == "2.9.2"
    assert document["firmware"]["url"].endswith("/octopad-2.9.2.bin")


def test_a_flipped_image_byte_fails(release):
    out, header = release
    image = out / "octopad-2.9.2.bin"
    data = bytearray(image.read_bytes())
    data[-1] ^= 1
    image.write_bytes(bytes(data))
    assert run("--verify", str(out), "--public-key-header", str(header)).returncode == 1


def test_an_edited_manifest_fails(release):
    out, header = release
    manifest = out / "firmware.json"
    manifest.write_text(manifest.read_text().replace("stable", "beta"))
    assert run("--verify", str(out), "--public-key-header", str(header)).returncode == 1


def test_the_image_must_carry_the_version(tmp_path):
    key = ec.generate_private_key(ec.SECP256R1())
    pem = tmp_path / "k.pem"
    pem.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                      serialization.PrivateFormat.PKCS8,
                                      serialization.NoEncryption()))
    image = tmp_path / "x.bin"
    image.write_bytes(b"no version in here")
    result = run("--version", "2.9.2", "--tag", "v2.9.2", "--base-url", "https://x/releases/download/v2.9.2",
                 "--firmware", str(image), "--key", str(pem), "--out", str(tmp_path / "o"))
    assert result.returncode != 0


def _make_key_and_app(tmp_path):
    key = ec.generate_private_key(ec.SECP256R1())
    pem = tmp_path / "fw.key.pem"
    pem.write_bytes(key.private_bytes(serialization.Encoding.PEM,
                                      serialization.PrivateFormat.PKCS8,
                                      serialization.NoEncryption()))
    der = key.public_key().public_bytes(serialization.Encoding.DER,
                                        serialization.PublicFormat.SubjectPublicKeyInfo)
    header = tmp_path / "pub.h"
    header.write_text("{ " + ", ".join("0x%02x" % b for b in der) + " }")
    app = b"\xE9" + b"\x00" * 63 + b"2.9.2\x00" + b"\xAA" * 64
    image = tmp_path / "octopad.ino.bin"
    image.write_bytes(app)
    return pem, header, image, app


def test_merged_factory_image_is_trimmed_and_verified(tmp_path):
    pem, header, image, app = _make_key_and_app(tmp_path)
    merged = b"\xE9" + b"\x11" * (0x10000 - 1) + app + b"\xFF" * 16384
    merged_path = tmp_path / "octopad.ino.merged.bin"
    merged_path.write_bytes(merged)
    out = tmp_path / "dist"
    built = run("--version", "2.9.2", "--tag", "v2.9.2", "--base-url",
                "https://github.com/o/r/releases/download/v2.9.2", "--firmware", str(image),
                "--merged", str(merged_path), "--key", str(pem), "--out", str(out))
    assert built.returncode == 0, built.stderr
    assert run("--verify", str(out), "--public-key-header", str(header)).returncode == 0
    doc = json.loads((out / "firmware.json").read_text())
    factory = doc["factory"]
    assert factory["url"].endswith("/octopad-2.9.2-merged.bin")
    assert factory["address"] == 0
    out_merged = (out / "octopad-2.9.2-merged.bin").read_bytes()
    assert len(out_merged) == factory["size"]
    assert len(out_merged) < len(merged)
    assert out_merged[0x10000:0x10000 + len(app)] == app

    # Flipping a byte in the merged image must fail verification.
    tampered = bytearray(out_merged)
    tampered[10] ^= 1
    (out / "octopad-2.9.2-merged.bin").write_bytes(bytes(tampered))
    assert run("--verify", str(out), "--public-key-header", str(header)).returncode == 1


def test_mismatched_or_invalid_merged_image_fails(tmp_path):
    pem, _, image, app = _make_key_and_app(tmp_path)
    bad_magic = tmp_path / "bad_magic.bin"
    bad_magic.write_bytes(b"\x00" * 0x10000 + app)
    res1 = run("--version", "2.9.2", "--tag", "v2.9.2", "--base-url",
               "https://github.com/o/r/releases/download/v2.9.2", "--firmware", str(image),
               "--merged", str(bad_magic), "--key", str(pem), "--out", str(tmp_path / "o1"))
    assert res1.returncode != 0

    bad_slice = tmp_path / "bad_slice.bin"
    bad_slice.write_bytes(b"\xE9" + b"\x11" * (0x10000 - 1) + b"\xE9" + b"\x00" * (len(app) - 1))
    res2 = run("--version", "2.9.2", "--tag", "v2.9.2", "--base-url",
               "https://github.com/o/r/releases/download/v2.9.2", "--firmware", str(image),
               "--merged", str(bad_slice), "--key", str(pem), "--out", str(tmp_path / "o2"))
    assert res2.returncode != 0
