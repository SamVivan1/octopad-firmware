# octopad-firmware

Firmware for the OctoPad 8-key macropad (ESP32-C3): USB serial, BLE and a
standalone action table. It is consumed by two apps:

- [`octopad`](https://github.com/SamVivan1/octopad), the Python app (Windows and Linux)
- [`octopad-rs`](https://github.com/SamVivan1/octopad-rs), the Rust app

## Layout

| Path | Content |
|------|---------|
| `octopad/` | the Arduino sketch (`octopad.ino`, `ota.*`, version and key headers). The folder name must equal the sketch name |
| `docs/protocol.md` | the pad protocol, the contract between firmware and apps |
| `scripts/` | `build_firmware.sh`, `set_version.py`, `gen_signing_keys.py` |
| `tests/` | host-side tests |
| `VERSION` | the firmware version; `scripts/set_version.py` writes it into the sketch |

## Build

```sh
scripts/build_firmware.sh            # compile (needs arduino-cli)
scripts/build_firmware.sh --upload   # compile and flash
```

Never flash a board that has not answered `WHO` with `HELLO:OCTOPAD:…`;
other ESP32-C3 boards share the USB vendor ID.

## Status

The repository was split out of `octopad` with its history. Still to do, in
order (see the design in
[`octopad-rs/docs/firmware-contract.md`](https://github.com/SamVivan1/octopad-rs/blob/main/docs/firmware-contract.md)):

1. first signed release (workflow ready; needs the `FIRMWARE_SIGNING_KEY` secret in the `release` environment);
2. both apps read that feed and drop their own copies of the sources and the
   protocol document;
3. test vectors in `vectors/`, replayed by both apps in CI;
4. the `CAPS:` handshake and the `padtype` capability.

The firmware signing key stays outside the repository.
