# Partition map (16 MB)

From [`partitions.csv`](../partitions.csv):

| Name | Type | Offset | Size | Role |
|------|------|--------|------|------|
| nvs | data | `0x9000` | 20 KB | NVS |
| otadata | data | `0xe000` | 8 KB | Which OTA app boots |
| **factory** | app | `0x10000` | **1.5 MB** | **Basilauncher (protected)** |
| ota_0 | app | `0x190000` | 6 MB | Guest A (large apps) |
| ota_1 | app | `0x790000` | 3.75 MB | Guest B |
| ota_2 | app | `0xB50000` | 2.5 MB | Guest C |
| ota_3 | app | `0xDD0000` | 512 KB | Guest D (small tools) |
| ota_4 | app | `0xE50000` | 512 KB | Guest E (small tools) |
| spiffs | data | `0xED0000` | 1 MB | LittleFS / Meshtastic InternalFS |
| coredump | data | `0xFD0000` | 192 KB | Crash dumps |

## Design notes

- **Factory is never written by the on-device UI.** Install / Clear only touch
  empty or selected OTA slots.
- **Best-fit install** picks the smallest empty slot that fits the `.bin` size.
- **`spiffs`** is required for guests that mount a Meshtastic-style internal
  filesystem; without it they often hang at “Booting 100%”.
- **Changing the map** needs the partition table written at `0x8000` (see
  [flashing.md](flashing.md)); the everyday upload never touches it. A slot
  whose start offset moves loses its app, which then has to be reinstalled.
- Slots run largest to smallest (A to E), and Home lists them in that order.
- Bootloader image must remain **< 28 KB** so `0x7000` can hold the RST
  double-press flag word.

See also [guest-apps.md](guest-apps.md) and [flashing.md](flashing.md).
