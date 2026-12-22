# Offline card maintenance on Windows

This is a development utility. Guest formatting, in-game saves and cold
reloads have been tested on disposable Windows virtual cards.
The utility cannot format an image or activate a legacy snapshot.
Keep the old folders, card images, firmware and all sidecars private. Never
point a runner profile at emulator storage.

Build the CMake target `reape3_card`. Stop the runner first. Every path argument
must be absolute. Supply an existing, trusted parent directory for each new
destination. A failed operation has a nonzero exit code. Preserve any pending
output for diagnosis and use a different, fresh destination for a retry.

| Command | Effect |
| --- | --- |
| `reape3_card blank PROFILE 1` | Create the first slot as erased NAND. Use `2` for the second slot. An existing slot is never replaced. This does no filesystem formatting. |
| `reape3_card export PROFILE 1 NEW_FILE` | Exclusively open a closed slot, recover and checkpoint it, then write a verified standalone copy to a new file. |
| `reape3_card import-copy NEW_PROFILE` | Pick a closed raw .ps2 file. The utility reads that file only, verifies the copied bytes and installs a private first slot in a new profile. It never searches emulator settings or writes back. |
| `reape3_card snapshot LEGACY_SLOT_ONE NEW_SNAPSHOT` | Read both legacy folders and preserve the inventory and contents together. This makes no card image and activates no saves. |

An image has 8,650,752 bytes including spare data. A header, a data-only dump,
an unsupported capacity or a missing sidecar requires investigation. A file of
the right size can still contain bad data. Import verifies copy integrity only.
Keep the entire profile together for crash recovery. Do not remove a lock,
journal, original, previous generation or temporary file to force a mount.

For a snapshot, explicitly select the old first slot. Check the previous
`PS2X_MEMCARD_DIR` or the old `mc0` beside the ELF or in the former working
directory. A first slot named `mc0` maps to sibling `mc1`. A custom name maps
to the same name with `_slot1` appended. Ambiguous nested slots need manual
resolution. Use a dedicated save directory and close all writers first.

Each inventory row records the slot number, file or directory, slash-separated
hexadecimal CP932 name components, numbered binary payload, length, SHA-256,
creation time and last write time in Windows FILETIME units. An empty slot
gets a separate row. Names that cannot round-trip, links, busy files, raw
card files and oversized trees fail preflight. Capacity checks here only
bound the data size. Guest filesystem overhead and metadata still need a
real format, copy, cold readback and comparison before migration can ship.

The development runner leaves the card disconnected unless `PS2X_CARD_PROFILE`
selects a provisioned private directory or `default` for the per-user profile.
The Windows development interpreter installs a [built-in guest resident](../../../ps2xIOP/guest/README.md)
for a selected profile. It needs no console BIOS. Keep `REAPE3_DEV_LEGACY_MC=OFF`
and set `PS2X_CARD_SLOT2=1` only with a provisioned second slot. A missing or
busy image, invalid journal or failed guest startup prevents setup. Exit the
runner cleanly to checkpoint both slots before copying a profile.
`PS2X_CARD_TRACE=1` logs bounded command metadata. No ROM or card ships here.
