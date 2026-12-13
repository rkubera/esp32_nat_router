# Tab5 ESP32-C6 firmware — patched 1.4.1

The Tab5 C6 runs ESP-Hosted 1.4.1. Upstream has a known uplink-overload
wedge (espressif/esp-hosted-mcu#221): when the to-host queue fills, the
Wi-Fi task blocks on `xQueueSend(..., portMAX_DELAY)` and the AP stops
beaconing; only a power cycle recovers it.

## Files

- `network_adapter-1.4.1-patched.bin` — patched C6 application image
  (bounded queue/send waits, drop on timeout). Build size 1,123,376 B.
  sha256 aa051946222155a37c76ad8c6cda0579e29460d04a631d0a6d3345bada43c00d
- `network_adapter-1.4.1-factory-app.bin` — factory 1.4.1 application
  image extracted from M5's merged 0x0 image at offset 0x10000, for
  rollback. sha256 cb169b09a890037af4250bd93c33c394037a55b801ba1cc0a4c1210e60c68902
- `patch_slave_141.py` — applies the source changes to an esp_hosted
  1.4.1 tree (also fixes the IDF 5.5 field names so it builds).

Slave WiFi config used for the patched build: `CONFIG_ESP_WIFI_TX_BA_WIN=32`,
`CONFIG_ESP_WIFI_RX_BA_WIN=32`, `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM=16`
(TX BA is compile-time in the slave; the host init config does not send it).

The factory merged image (bootloader + partition table + app) is in
`../firmware_c6_backup/` for wired recovery. The C6 partition layout is:

    nvs 0x9000 16K, otadata 0xd000 8K, phy_init 0xf000 4K,
    ota_0 0x10000 1536K, ota_1 0x190000 1536K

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
