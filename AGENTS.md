# Working on octopad-firmware

This repository holds the ESP32-C3 Arduino sketch, BLE OTA updater, wire protocol specification, signing/build scripts, and contract test vectors for OctoPad.

## Build and test

```sh
python -m pytest -q tests
scripts/build_firmware.sh            # compile build/octopad.ino.bin
scripts/build_firmware.sh --upload   # compile and flash
```

## Rules

- Never flash or write to a board that has not answered `WHO` with `HELLO:OCTOPAD:...`; other ESP32-C3 boards share USB vendor ID `0x303A`.
- `docs/protocol.md` is the source of truth for the wire protocol. Update it whenever commands, events, `INFO` fields, or capabilities change.
- Update `VERSION` using `scripts/set_version.py` so `VERSION` and `octopad/firmware_version.h` always match.
- Keep signing keys outside the repository.

## Keep the website docs in sync

Whenever a firmware feature, GPIO pin, timing default, LED pattern, protocol command, capability, or release changes, update the matching page in `../octopad-web/src/docs/content/` (`hardware.md`, `firmware.md`, `protocol.md`, `changelog.md`) and run:

```sh
cd ../octopad-web && npm run docs:sync && npm run docs:check && npm test && npm run build
```
