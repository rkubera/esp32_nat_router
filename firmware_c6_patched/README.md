# Tab5 ESP32-C6 firmware — patched 1.4.1

The Tab5 C6 runs ESP-Hosted 1.4.1. Upstream has a known uplink-overload
wedge (espressif/esp-hosted-mcu#221): when the to-host queue fills, the
Wi-Fi task blocks on `xQueueSend(..., portMAX_DELAY)` and the AP stops
beaconing; only a power cycle recovers it.

## Files

- `network_adapter-1.4.1-patched.bin` — patched C6 application image
  (bounded queue/send waits, drop on timeout, TB5P marker TLV). Build size 1123408 B.
  sha256 4aaf9a4730f666c611e591f6db58aa512bb4a3d1410f1d7fc145279bbd4b2f1a
- `network_adapter-1.4.1-factory-app.bin` — factory 1.4.1 application
  image extracted from M5's merged 0x0 image at offset 0x10000, for
  rollback. sha256 cb169b09a890037af4250bd93c33c394037a55b801ba1cc0a4c1210e60c68902
- `c6fw_partition.bin` — the same image packaged for the P4 `c6fw`
  partition: 4-byte little-endian length followed by the app image.
  Flash it at `0xa40000` (see `partitions_tab5.csv`).
- `patch_slave_141.py` — applies the source changes to an esp_hosted
  1.4.1 tree: bounded queue/TX slots, the TB5P marker TLV, and the IDF 5.5
  field-name fixes. Reproduces the committed image.

Slave WiFi config used for the patched build: `CONFIG_ESP_WIFI_TX_BA_WIN=32`,
`CONFIG_ESP_WIFI_RX_BA_WIN=32`, `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=16`
(TX BA is compile-time in the slave; the host init config does not send it).

The factory merged image (bootloader + partition table + app) is in
`../firmware_c6_backup/` for wired recovery. The C6 partition layout is:

    nvs 0x9000 16K, otadata 0xd000 8K, phy_init 0xf000 4K,
    ota_0 0x10000 1536K, ota_1 0x190000 1536K

The P4 keeps this image in its `c6fw` flash partition
(`c6fw_partition.bin`: 4-byte LE length + app image) and, on
boot, auto-OTAs a C6 that reports 1.4.1 without the TB5P
marker. Newer/older C6 versions are left untouched. The transfer uses
the esp_hosted RPC OTA path over SDIO (`esp_hosted_slave_ota_buf`), so
no HTTP server, WiFi link or USB cable is involved. Before sending, the
host checks the image header (ESP32-C6 chip id) and the app SHA-256
appended to the image; a partially flashed `c6fw` partition is skipped
instead of being written to the C6. An NVS flag tracks an update that was
cut short: after a power loss or clean reboot the host retries on the next
boot (the C6 still runs its old image and keeps its active slot intact),
while a panic/WDT/brownout during the update makes it skip one boot so it
cannot loop.

## Build and flash the P4 (with the C6 image)

`./flash_tab5.sh [serial-port]` builds the P4 app with `sdkconfig.tab5`
(generated from `sdkconfig.defaults` + `sdkconfig.defaults.esp32p4` if it
does not exist yet),
repackages the C6 image into `c6fw_partition.bin`, reads the `c6fw` offset
from the freshly generated partition table, and flashes bootloader,
partition table, app and C6 image in one pass (default port: first
`/dev/cu.usbmodem*`). `MONITOR=1 ./flash_tab5.sh` opens the monitor after
flashing. This is the only way a device gets the `c6fw` partition; a web
OTA updates the app alone, so auto-patch stays inactive there.

## OTA from the Tab5 (no USB-TTL)

1. Serve the image over HTTP from a host the Tab5 can reach (same AP/LAN).
   Example: `python3 -m http.server 8099` in this directory.
2. On the Tab5 console:
   `slave_ota http://<server-ip>:8099/network_adapter-1.4.1-patched.bin`
3. The host downloads the image, writes it to the C6 `ota_1` over SDIO,
   the C6 reboots into it, and the host restarts once.
4. Rollback: repeat with `network_adapter-1.4.1-factory-app.bin`.

If the C6 no longer boots the hosted link, recover it with the wired
procedure from M5 docs (USB-TTL to the C6 download header) and the
factory merged image.

## Host-side fixes that go with this

- `sdio_read_task`: preallocate 2 x 32 KB streaming RX buffers. The C6
  aggregates up to 16 frames (~24 KB) per SDIO stream; allocating that
  in the hot path failed under fragmentation and dropped the upload.
- `sdio_read_task`: bounded 100 ms wait, poll the pending length on
  timeout, never restart the host on an SDIO read error.
- 128 KB internal DMA reserve, no host->slave data throttle.
