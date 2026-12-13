# ESP32 NAT Router — M5Stack Tab5 port

> **This repository targets the M5Stack Tab5 (ESP32-P4 + ESP32-C6) only.**
> It is a fork of [martin-ger/esp32_nat_router](https://github.com/martin-ger/esp32_nat_router)
> with an on-device touch UI, a battery gauge, C6 firmware patching and a
> `c6fw` partition. If you need the original ESP32, ESP32-C3, ESP32-C5,
> ESP32-C6 or ESP32-S3 builds, use the upstream repository — those targets
> are unchanged here.

## Changes from upstream (M5Stack Tab5 port)

<table>
  <tr>
    <td><img src="docs/tab5/home.png" width="250" alt="Tab5 status screen"></td>
    <td><img src="docs/tab5/setup.png" width="250" alt="Tab5 setup screen"></td>
    <td><img src="docs/tab5/vpn.png" width="250" alt="Tab5 VPN screen"></td>
  </tr>
  <tr>
    <td align="center">Status, uplink AP and battery</td>
    <td align="center">On-device setup</td>
    <td align="center">WireGuard VPN</td>
  </tr>
</table>

The Tab5 has no native Wi-Fi on the ESP32-P4. The router runs on the P4 and
uses the ESP32-C6 as a Wi-Fi coprocessor through `esp_hosted` over SDIO. The
P4 also drives the 720x1280 MIPI-DSI panel and the GT911 touch controller.

### What is different

- **Tab5 target and UI.** Portrait LVGL UI on the device: live status (AP
  SSID/IP, connected clients, **uplink AP name and RSSI**, VPN state, byte
  counters, uptime, battery), setup page, Wi-Fi scan with join dialog, VPN
  page (SD import, manual setup, QR scan), power off, screen timeout and
  wake-on-touch/IMU.
- **Battery gauge.** INA226 on the battery rail, USB-C presence latched so a
  full pack on USB is not treated as running on battery. The percentage is
  hidden for the whole USB session. On battery the board powers off after
  10 minutes without a client, and a critical pack triggers a double beep
  every 3 minutes.
- **Battery type is a build option** (menuconfig -> *Tab5 battery*). The
  default is the standard Tab5 NP-F550 (2S Li-ion, 8.23 V full, 6.0 V
  shutdown, as documented by M5Stack). A 2S LiPo option maps 4.20 V/cell
  (8.40 V) full and 3.20 V/cell (6.40 V) empty. The gauge remains a voltage
  estimate because the INA226 has no coulomb counter.
- **VPN.** The VPN page reflects live state, applies changes without a reboot,
  and the manual form matches the web UI fields (endpoint/port, tunnel IP,
  netmask, DNS, MTU, enabled, kill switch, route all).
- **Web UI.** The footer links to this fork. All upstream pages (config,
  mappings, firewall, scan, VPN import/export, OTA upload) remain available.
- **16 MB partition layout** (`partitions_tab5.csv`): `ota_0`/`ota_1` 4 MB each,
  2 MB FAT storage, 128 KB coredump, and a 1.5 MB `c6fw` partition holding the
  patched C6 image.

### C6 firmware patching

Upstream esp-hosted-mcu has a known overload bug
([espressif/esp-hosted-mcu#221](https://github.com/espressif/esp-hosted-mcu/issues/221)):
when the to-host queue fills, the slave blocks forever in
`xQueueSend(..., portMAX_DELAY)` and the AP stops beaconing until power cycle.

The C6 in this fork runs a patched esp_hosted **1.4.1** slave:

- data-path queue waits are bounded (20 ms) and frames are dropped instead of
  blocking the Wi-Fi task; SDIO TX slots use a 50 ms wait and drop,
- `TX_BA_WIN`/`RX_BA_WIN` are 32 and static RX buffers 16,
- the reported esp_hosted version stays **1.4.1**, so other hosts do not
  reject or misinterpret the firmware.

To distinguish the patched build without changing the version, the slave adds
a `TB5P` marker TLV to the `INIT` event. Other hosts skip unknown TLVs by
length; this host latches a flag and reports `C6 patches: active (Tab5)` in
`show status`.

The P4 patches an old C6 automatically on boot:

1. query the C6 version and wait for the marker,
2. act only if the C6 reports **1.4.1 without the marker**; newer or older
   versions are left untouched,
3. read the image from the P4's `c6fw` partition and send it over the
   esp_hosted RPC OTA path (SDIO only, no HTTP server, no USB cable),
4. validate the image first (ESP32-C6 header plus the SHA-256 appended by
   ESP-IDF) so a partially flashed partition is never sent,
5. restart the host once; the next boot sees the marker and does nothing.

Power loss during the transfer is safe: OTA writes only the inactive C6 slot
and the OTA metadata is switched after validation. On the next power-up the
P4 simply retries; after a panic/WDT/brownout it skips one boot to break a
possible loop. The image, a factory rollback app and a patch script are in
`firmware_c6_patched/` (see its README).

### Building and flashing the Tab5

Requirements: ESP-IDF 5.5.2 and internet access on the first build (the
component manager fetches esp_hosted, LVGL, the Tab5 BSP, etc.).

```bash
git clone https://github.com/rkubera/esp32_nat_router.git
cd esp32_nat_router
./flash_tab5.sh                 # auto-detects /dev/cu.usbmodem*
./flash_tab5.sh /dev/cu.usbmodem101
```

The script generates `sdkconfig.tab5` from the tracked defaults if it does not
exist, builds the P4 app, repackages the C6 image into `c6fw` and flashes the
bootloader, partition table, app and C6 image in one pass. `MONITOR=1
./flash_tab5.sh` opens the monitor afterwards. To select the battery type run
`idf.py -B build_tab5 -D SDKCONFIG=sdkconfig.tab5 menuconfig` and open
*Tab5 battery*.

A web OTA updates the P4 app only; the `c6fw` partition is created by the USB
flash above and is intentionally not rewritten by web updates.

This is a firmware to use the ESP32 as WiFi NAT router. It routes between the network of the AP interface and the STA or ETH interface as uplink network. It can also work as a VPN router using WireGuard as uplink.

## Video

A video introduction to the project is on YouTube:

[![ESP32 NAT Router video](https://img.youtube.com/vi/LYB6vbwZsc0/hqdefault.jpg)](https://youtu.be/LYB6vbwZsc0)

[Watch on YouTube](https://youtu.be/LYB6vbwZsc0)

## Other WiFi Router/Repeater Projects
Starting from this code base I started several spin-off projects with slightly differrent scope. These are all (ab)using the ESP as a minimal network device. 

- **Layer 2 WiFi Repeater**: Finally we have it - the **WiFi Repeater**, a layer 2 network bridge between STA and AP (no NAT, no DHCP, just plain frame forwarding in one broadcast domain, i.e. one IP network segment). You currently find it's sources in the [esp32_wifi_repeater](https://github.com/martin-ger/esp32_nat_router/tree/esp32_wifi_repeater) branch of this repo, that is still under development, but it works generally with good performance and makes it a >2$ WiFi extender.
- **WiFi Access Point**: If you have a **W32-ET01 board** and you are looking for a plain ESP32 **Ethernet AP**, or correctly for an **Ethernet to WiFi Layer 2 Bridge**, check out [esp32_eth_wifi_bridge](https://github.com/martin-ger/esp32_eth_wifi_bridge). 
- **Ethernet Router**: If you are looking for an ESP32 NAT router with reverse direction, i.e. **WiFi STA as uplink** (Internet) and **Ethernet as downlink** (LAN), check out [esp32_ethernet_router](https://github.com/martin-ger/esp32_ethernet_router). Here I also experiment with support for the common WIZnet W5500 SPI Ethernet NIC.
- **PPPoE Router**: If you ever consider using the ESP32 as an open-source ISP router, have a look at the [esp32_PPPoE_router](https://github.com/martin-ger/esp32_PPPoE_router). It adds PPPoE as additional Ethernet uplink option. So it could be used directly on an ISP modem.
- **VPN Gateway**: If you need more than a WireGuard uplink, check out the [esp32_vpn_gateway](https://github.com/martin-ger/esp32_vpn_gateway). It adds a **WireGuard server** for up to 8 clients (keys, configs and QR codes generated on the device), so phones and laptops can dial *in* and reach the AP network, and a **LAN gateway** that lets machines on your VPN reach hosts on the uplink network. It runs on the dual-core ESP32 and ESP32-S3 (incl. WT32-ETH01 and ESP32-POE-ISO) and is meant for remote access to IoT networks with low traffic demands.
- **ESP8266 NAT Router/Repeater**: The *grandfather* of all these projects, a feature monster once build on the NONOS-SDK for the [ESP8266](https://github.com/martin-ger/esp_wifi_repeater).

## Use cases for the NAT Router:
- Simple range extender for an existing WiFi network
- An additional WiFi network with different SSID/password and restricted access for guests or IoT devices
- VPN-Router using WireGuard
- Converter from a corporate (WPA2-Enterprise) network to a regular (WPA-PSK) network for simple devices
- Classic WiFi router with Ethernet uplink
- MCP-server to control your network using agentic AI
- Presence detection and network monitoring in a Home Assistant IoT network
- Debugging and monitoring of WiFi devices

## Key Features

- **NAT Routing**: Full WiFi NAT router with IP forwarding (15+ Mbps throughput)
- **WireGuard VPN**: Optional VPN tunnel for upstream traffic with automatic MSS clamping and Path MTU
- **DHCP Reservations**: Assign fixed IPs to specific MAC addresses
- **Port Forwarding**: Map external ports to internal devices
- **Firewall**: Define ACL to restrict or monitor traffic
- **PCAP Capture**: Live packet capture can be streamed to Wireshark or other network tools
- **WPA2-Enterprise Support**: Connect to corporate networks (PEAP, TTLS, TLS) and convert them to WPA2-PSK
- **5 GHz WiFi**: Dual-band support on ESP32-C5 with configurable band preference (auto/2.4 GHz/5 GHz)
- **Ethernet Support**: Use a W32-ET01 board with LAN8720 PHY to get Ethernet uplink
- **Web Interface**: Web UI with password protection for easy configuration
- **Serial Console**: Full CLI for advanced configuration
- **SSH Console**: Network-accessible CLI via SSH (encrypted connection, per-interface binding)
- **LED Status Indicator**: Visual feedback via plain GPIO LED or addressable LED strip (WS2812/SK6812) with color-coded status
- **OLED Display**: Status display on 72x40 I2C SSD1306 OLEDs (as found on some ESP32-C3 mini boards)
- **MQTT Home Assistant**: Publish telemetry and per-client stats to MQTT with HA auto-discovery
- **MCP Bridge (AI-Ready)**: BETA - Control the router from AI assistants (Claude, etc.) via the Model Context Protocol
- **mDNS**: The router is reachable as `esp32-nat-router.local` via mDNS/Bonjour — no need to look up the IP address.
- **OTA Updates**: Flash new firmware directly from the Web UI

The maximum number of simultaniously connected WiFi clients is 8 (5 on the ESP32c3) due to RAM limitations (uses about 5KB per client). Each of the features: Web Interface, PCAP Capture, Wireguard VPN, SSH Console, WPA Enterprise and MQTT Home Assistant require several KB of additional RAM. So using all of them at once will probably burst the ESP32's ressources. Unused/disabled features are optimized for minimal to no RAM usage. Have a look at remaining heap size if in doubt.

## First Boot

After first boot the ESP32 NAT Router will offer a WiFi network with an open AP and the ssid "ESP32_NAT_Router". Configuration can either be done via a web interface or via the serial console.

1. Connect to the **ESP32_NAT_Router** WiFi network
2. Open **http://esp32-nat-router.local** (or http://192.168.4.1) in your browser
3. Configure your upstream WiFi and AP settings on the Getting Started page
4. Click **Save & Reboot**

<img src="https://raw.githubusercontent.com/martin-ger/esp32_nat_router/master/UI_Index.png">

## Flashing Pre-built Binaries

### Web Installer (Easiest)

Flash directly from your browser — no tools or command line required:

**[Open Web Installer](https://martin-ger.github.io/esp32_nat_router/)**

Requires a browser with Web Serial API. Select your firmware variant (WiFi or Ethernet) and click "Connect & Install".

### esptool (Command Line)

Install [esptool](https://github.com/espressif/esptool) and flash using the pre-built binaries from the `firmware_*` directories. Example for ESP32:

```bash
esptool.py --chip esp32 \
--before default_reset --after hard_reset write_flash \
-z --flash_mode dio --flash_freq 40m --flash_size detect \
0x1000 firmware_esp32/bootloader.bin \
0x8000 firmware_esp32/partition-table.bin \
0xf000 firmware_esp32/ota_data_initial.bin \
0x20000 firmware_esp32/esp32_nat_router.bin
```

Pre-built binaries are available for: **ESP32**, **ESP32-C3**, **ESP32-C5**, **ESP32-C6**, **ESP32-S3**, and **WT32-ETH01** (Ethernet).

See the [Installation](https://github.com/martin-ger/esp32_nat_router/wiki/Installation) wiki page for all chip-specific commands.

## Documentation

Full documentation is available in the [Wiki](https://github.com/martin-ger/esp32_nat_router/wiki):

| Page | Description |
|------|-------------|
| [Web Interface](https://github.com/martin-ger/esp32_nat_router/wiki/Web-Interface) | Web UI pages, security, backup/restore |
| [WiFi and Network](https://github.com/martin-ger/esp32_nat_router/wiki/WiFi-and-Network) | DHCP reservations, port forwarding, WPA2-Enterprise, TTL, DNS |
| [Firewall](https://github.com/martin-ger/esp32_nat_router/wiki/Firewall) | ACL packet filtering rules and configuration |
| [Packet Capture](https://github.com/martin-ger/esp32_nat_router/wiki/Packet-Capture) | PCAP streaming to Wireshark |
| [WireGuard VPN](https://github.com/martin-ger/esp32_nat_router/wiki/WireGuard-VPN) | VPN tunnel configuration and server setup |
| [Remote Console](https://github.com/martin-ger/esp32_nat_router/wiki/Remote-Console) | Network-accessible CLI via TCP |
| [Security](https://github.com/martin-ger/esp32_nat_router/wiki/Security) | Hardening guide: interface binding, VPN, ACL, credential handling |
| [MQTT Home Assistant](https://github.com/martin-ger/esp32_nat_router/wiki/MQTT-Home-Assistant) | MQTT telemetry with HA auto-discovery |
| [MCP Bridge](https://github.com/martin-ger/esp32_nat_router/wiki/MCP-Bridge) | AI assistant integration via Model Context Protocol |
| [CLI Reference](https://github.com/martin-ger/esp32_nat_router/wiki/CLI-Reference) | Full command listing for the serial/remote console |
| [NVS Storage](https://github.com/martin-ger/esp32_nat_router/wiki/NVS-Storage) | Reference of all persisted configuration keys |
| [Hardware](https://github.com/martin-ger/esp32_nat_router/wiki/Hardware) | LED status, OLED display, antenna switch, factory reset |
| [WT32-ETH01](https://github.com/martin-ger/esp32_nat_router/wiki/WT32-ETH01) | Ethernet uplink variant (LAN8720 PHY) |
| [Installation](https://github.com/martin-ger/esp32_nat_router/wiki/Installation) | Flashing pre-built binaries |
| [Building](https://github.com/martin-ger/esp32_nat_router/wiki/Building) | Compiling from source with ESP-IDF or PlatformIO |

## Building from Source

```bash
idf.py menuconfig    # Enable LWIP IP forwarding, NAT, and L2-to-L3 copy
idf.py build
idf.py flash monitor
```

See the [Building](https://github.com/martin-ger/esp32_nat_router/wiki/Building) wiki page for PlatformIO, WT32-ETH01, and multi-target build instructions.

## Performance

The performance of the Router depends on several factors, of course including WiFi signal strength and congestion of the used frequencies. Expect something in the range from 5 - 15 mbps under reasonable conditions. Single video streams should be possible, but it is not intended as a 2$ full replacement for a professional home router.

Internally the speed depends on the processing power of the used ESP32 chip (single core vs. dual core, clock speed) and available RAM for buffering. All "hot pathes", i.e. the direct routing of packets are optimized, any additional features, especially VPN, ACL processing, per client statistics, and packet capturing, introduce some delays. If you need maximum speed, dynamically disable all unused features in the configuration. However in default config everything is already disabled, the only major feature, that is running, is the web interface. Especially on the C3 and C5 with small RAM (and combined DRAM and IRAM) disabling it can result in an additional performance boost, due to the additional buffer space. If required, you can re-enable it via the remote console at any time (with a reboot).

## Licence

The WireGuard submodul has the following licence_
```
Copyright (c) 2021 Kenta Ida (fuga@fugafuga.org)

The original license is below:
Copyright (c) 2021 Daniel Hope (www.floorsense.nz)
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted provided that the following conditions are met:
* Redistributions of source code must retain the above copyright notice, this
  list of conditions and the following disclaimer.
* Redistributions in binary form must reproduce the above copyright notice, this
  list of conditions and the following disclaimer in the documentation and/or
  other materials provided with the distribution.
* Neither the name of "Floorsense Ltd", "Agile Workspace Ltd" nor the names of
  its contributors may be used to endorse or promote products derived from this
  software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Author: Daniel Hope <daniel.hope@smartalock.com>
```
