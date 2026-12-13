#!/usr/bin/env python3
"""Patch an esp_hosted 1.4.1 tree for the Tab5 C6.

Usage: patch_slave_141.py <path-to-espressif__esp_hosted-1.4.1>

Changes:
  * send_to_host_queue(): data path waits 20 ms and drops instead of
    blocking forever (espressif/esp-hosted-mcu#221).
  * sdio_write() and the INIT send: TX slot waits 50 ms and drops.
  * IDF 5.5 renamed wifi_sta_config_t.reserved to reserved1 and removed
    he_reserved.
"""
import sys
from pathlib import Path

root = Path(sys.argv[1] if len(sys.argv) > 1 else ".")
slave = root / "slave/main"

p = slave / "app_main.c"
s = p.read_text()
old = "\tint ret = xQueueSend(to_host_queue[queue_type], buf_handle, portMAX_DELAY);"
new = ("\t/* Data path: never block the Wi-Fi task forever on a full to-host\n"
       "\t * queue; drop the frame and let TCP retransmit. */\n"
       "\tTickType_t wait = (queue_type == PRIO_Q_OTHERS) ? pdMS_TO_TICKS(20) : portMAX_DELAY;\n"
       "\tint ret = xQueueSend(to_host_queue[queue_type], buf_handle, wait);")
if old in s:
    p.write_text(s.replace(old, new, 1))
    print("patched", p)

p = slave / "sdio_slave_api.c"
s = p.read_text()
old = ("\txSemaphoreTake(sdio_send_queue_sem, portMAX_DELAY);\n"
       "\tret = sdio_slave_send_queue(buf_handle.payload, buf_handle.payload_len,\n"
       "\t\t\tbuf_handle.payload, portMAX_DELAY);")
new = ("\tif (xSemaphoreTake(sdio_send_queue_sem, pdMS_TO_TICKS(50)) != pdTRUE) {\n"
       "\t\tESP_LOGW(TAG, \"sdio tx slot busy (init), dropping\");\n"
       "\t\tsdio_buffer_tx_free(buf_handle.payload);\n"
       "\t\treturn;\n"
       "\t}\n"
       "\tret = sdio_slave_send_queue(buf_handle.payload, buf_handle.payload_len,\n"
       "\t\t\tbuf_handle.payload, pdMS_TO_TICKS(50));\n"
       "\tif (ret != ESP_OK) {\n"
       "\t\txSemaphoreGive(sdio_send_queue_sem);\n"
       "\t}")
if old in s:
    s = s.replace(old, new, 1)
old = ("\txSemaphoreTake(sdio_send_queue_sem, portMAX_DELAY);\n"
       "\tret = sdio_slave_send_queue(sendbuf, total_len, sendbuf, portMAX_DELAY);")
new = ("\tif (xSemaphoreTake(sdio_send_queue_sem, pdMS_TO_TICKS(50)) != pdTRUE) {\n"
       "\t\tESP_LOGW(TAG, \"sdio tx slot busy, dropping frame\");\n"
       "\t\tsdio_buffer_tx_free(sendbuf);\n"
       "\t\treturn ESP_FAIL;\n"
       "\t}\n"
       "\tret = sdio_slave_send_queue(sendbuf, total_len, sendbuf, pdMS_TO_TICKS(50));\n"
       "\tif (ret != ESP_OK) {\n"
       "\t\txSemaphoreGive(sdio_send_queue_sem);\n"
       "\t}")
if old in s:
    s = s.replace(old, new, 1)
p.write_text(s)
print("patched", p)

p = slave / "slave_control.c"
s = p.read_text()
s = s.replace("p_a_sta->reserved = WIFI_CONFIG_STA_GET_RESERVED_VAL",
              "p_a_sta->reserved1 = WIFI_CONFIG_STA_GET_RESERVED_VAL", 1)
s = s.replace("WIFI_CONFIG_STA_SET_RESERVED_VAL(p_a_sta->reserved,",
              "WIFI_CONFIG_STA_SET_RESERVED_VAL(p_a_sta->reserved1,", 1)
s = s.replace("p_a_sta->he_reserved = WIFI_HE_STA_GET_RESERVED_VAL(p_c_sta->bitmask);",
              "/* he_reserved removed in IDF 5.5 */", 1)
p.write_text(s)
print("patched", p)

# TB5P marker in the INIT event. The host uses it to tell a patched 1.4.1
# from a factory one without changing the reported esp_hosted version;
# other hosts skip the unknown TLV by its length.
p = slave / "common/transport/esp_hosted_transport_init.h"
s = p.read_text()
old = "\tESP_PRIV_CAP_EXT, // extended capability (4 bytes)\n} ESP_PRIV_TAG_TYPE;"
new = ("\tESP_PRIV_CAP_EXT, // extended capability (4 bytes)\n"
       "\tESP_PRIV_FW_MARKER = 0x17, // Tab5 patch marker\n"
       "} ESP_PRIV_TAG_TYPE;")
if old in s:
    p.write_text(s.replace(old, new, 1))
    print("patched", p)

p = slave / "sdio_slave_api.c"
s = p.read_text()
old = ("\t*pos = ESP_PRIV_RX_Q_SIZE;          pos++;len++;\n"
       "\t*pos = LENGTH_1_BYTE;               pos++;len++;\n"
       "\t*pos = SDIO_RX_QUEUE_SIZE;          pos++;len++;\n"
       "\t/* TLVs end */")
new = ("\t*pos = ESP_PRIV_RX_Q_SIZE;          pos++;len++;\n"
       "\t*pos = LENGTH_1_BYTE;               pos++;len++;\n"
       "\t*pos = SDIO_RX_QUEUE_SIZE;          pos++;len++;\n"
       "\n"
       "\t/* Tab5 patch marker: other hosts skip unknown TLVs by length */\n"
       "\t*pos = ESP_PRIV_FW_MARKER;          pos++;len++;\n"
       "\t*pos = 4;                           pos++;len++;\n"
       "\t*pos = 'T';                         pos++;len++;\n"
       "\t*pos = 'B';                         pos++;len++;\n"
       "\t*pos = '5';                         pos++;len++;\n"
       "\t*pos = 'P';                         pos++;len++;\n"
       "\t/* TLVs end */")
if old in s:
    p.write_text(s.replace(old, new, 1))
    print("patched", p)
