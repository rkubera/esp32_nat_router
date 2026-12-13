#!/usr/bin/env python3
"""Robustness fixes for the managed esp_hosted 1.4.0 component.

The component is re-downloaded by the component manager, so these fixes
are re-applied on every configure.

sdio_drv.c:
  1. sdio_process_rx() freed copy_payload when the rx callback returned an
     error, but the callback (wlanif_input) already frees buff_to_free on
     every path, including failure. That double free corrupted the heap.
  2. All rx buffer allocations asserted on failure and restarted the board.
     Preallocate the streaming buffers up front and, if an allocation still
     fails, drop the frame instead of aborting.
  3. sdio_write_task() only ever cleared tx_needed, so one spurious
     semaphore made it replay a freed buffer forever.

transport_drv.c:
  4. The wifi tx path asserted when its mempool allocation failed under
     load. Report an error instead so lwIP drops/retransmits the frame.
"""
import sys
from pathlib import Path

root = Path(__file__).resolve().parent.parent
sdio = root / "managed_components/espressif__esp_hosted/host/drivers/transport/sdio/sdio_drv.c"
tdrv = root / "managed_components/espressif__esp_hosted/host/drivers/transport/transport_drv.c"

text = sdio.read_text() if sdio.exists() else ""

# 1. Double free of the rx payload.
old = (
    "\t\t\t\tret = chan_arr[buf_handle->if_type]->rx(chan_arr[buf_handle->if_type]->api_chan,\n"
    "\t\t\t\t\t\tcopy_payload, copy_payload, buf_handle->payload_len);\n"
    "\t\t\t\tif (unlikely(ret))\n"
    "\t\t\t\t\tHOSTED_FREE(copy_payload);\n"
)
new = (
    "\t\t\t\t/* The rx callback takes ownership of copy_payload\n"
    "\t\t\t\t * (buffer == buff_to_free) and frees it on every path,\n"
    "\t\t\t\t * including failure. Freeing it here as well was a\n"
    "\t\t\t\t * double free that corrupted the heap. */\n"
    "\t\t\t\tret = chan_arr[buf_handle->if_type]->rx(chan_arr[buf_handle->if_type]->api_chan,\n"
    "\t\t\t\t\t\tcopy_payload, copy_payload, buf_handle->payload_len);\n"
    "\t\t\t\t(void)ret;\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched double free", flush=True)

# 2a. copy_payload allocation failure: drop the frame, keep running.
old = (
    "\t\t\t\tuint8_t * copy_payload = (uint8_t *)g_h.funcs->_h_malloc(buf_handle->payload_len);\n"
    "\t\t\t\tassert(copy_payload);\n"
)
new = (
    "\t\t\t\tuint8_t * copy_payload = (uint8_t *)g_h.funcs->_h_malloc(buf_handle->payload_len);\n"
    "\t\t\t\tif (!copy_payload) {\n"
    "\t\t\t\t\tH_FREE_PTR_WITH_FUNC(buf_handle->free_buf_handle, buf_handle->priv_buffer_handle);\n"
    "\t\t\t\t\tESP_LOGE(TAG, \"rx payload alloc failed, dropping %u bytes\",\n"
    "\t\t\t\t\t\t(unsigned)buf_handle->payload_len);\n"
    "\t\t\t\t\tcontinue;\n"
    "\t\t\t\t}\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched copy_payload alloc", flush=True)

# 2b. Streaming rx buffer allocation must not assert.
old = (
    "\t\t*buf = (uint8_t *)MEM_ALLOC(len);\n"
    "\t\tassert(*buf);\n"
    "\t\tdouble_buf.buffer[index].buf_size = len;\n"
)
new = (
    "\t\t*buf = (uint8_t *)MEM_ALLOC(len);\n"
    "\t\tif (!*buf) {\n"
    "\t\t\tESP_LOGE(TAG, \"Failed to allocate %u byte rx buffer\", (unsigned)len);\n"
    "\t\t\treturn NULL;\n"
    "\t\t}\n"
    "\t\tdouble_buf.buffer[index].buf_size = len;\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched rx buffer alloc", flush=True)

# 2c. Preallocate both streaming rx buffers at full size before traffic.
old = (
    "\t// inform the slave device that we are ready\n"
    "\tsdio_generate_slave_intr(ESP_OPEN_DATA_PATH);\n"
    "\n"
    "\tfor (;;) {\n"
)
new = (
    "\t// inform the slave device that we are ready\n"
    "\tsdio_generate_slave_intr(ESP_OPEN_DATA_PATH);\n"
    "\n"
    "#if H_SDIO_HOST_RX_MODE == H_SDIO_HOST_STREAMING_MODE\n"
    "\t/* Allocate both streaming rx buffers up front, while memory is\n"
    "\t * plentiful, so the rx hot path never reallocates. */\n"
    "\tdouble_buf.write_index = 0;\n"
    "\t(void)sdio_rx_get_buffer(32768);\n"
    "\tdouble_buf.write_index = 1;\n"
    "\t(void)sdio_rx_get_buffer(32768);\n"
    "\tdouble_buf.write_index = 0;\n"
    "#endif\n"
    "\n"
    "\tfor (;;) {\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched rx prealloc", flush=True)

# 2d. Do not assert when the rx buffer is unavailable; drain the frame.
old = (
    "\t\t/* Allocate rx buffer */\n"
    "\t\trxbuff = sdio_rx_get_buffer(len_from_slave);\n"
    "\t\tassert(rxbuff);\n"
)
new = (
    "\t\t/* Allocate rx buffer */\n"
    "\t\trxbuff = sdio_rx_get_buffer(len_from_slave);\n"
    "\t\tif (!rxbuff) {\n"
    "\t\t\t/* Out of DMA-capable memory. Drain the pending frame in\n"
    "\t\t\t * block sized pieces so the slave keeps flowing instead of\n"
    "\t\t\t * aborting the whole router. */\n"
    "\t\t\tstatic uint8_t drain_buf[ESP_BLOCK_SIZE];\n"
    "\t\t\tdata_left = len_from_slave;\n"
    "\t\t\tdo {\n"
    "\t\t\t\tuint32_t chunk = data_left;\n"
    "#if H_SDIO_RX_BLOCK_ONLY_XFER\n"
    "\t\t\t\tchunk = ESP_BLOCK_SIZE;\n"
    "#endif\n"
    "\t\t\t\tif (chunk > ESP_BLOCK_SIZE)\n"
    "\t\t\t\t\tchunk = ESP_BLOCK_SIZE;\n"
    "\t\t\t\tret = g_h.funcs->_h_sdio_read_block(sdio_handle,\n"
    "\t\t\t\t\t\tESP_SLAVE_CMD53_END_ADDR - data_left,\n"
    "\t\t\t\t\t\tdrain_buf, chunk, ACQUIRE_LOCK);\n"
    "\t\t\t\tif (ret)\n"
    "\t\t\t\t\tbreak;\n"
    "\t\t\t\tdata_left -= (data_left > ESP_BLOCK_SIZE) ? ESP_BLOCK_SIZE : data_left;\n"
    "\t\t\t} while (data_left);\n"
    "\t\t\tSDIO_DRV_UNLOCK();\n"
    "\t\t\tESP_LOGE(TAG, \"Dropped rx frame (%ld bytes): no buffer\",\n"
    "\t\t\t\t(long)len_from_slave);\n"
    "\t\t\tcontinue;\n"
    "\t\t}\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched rx buffer null handling", flush=True)

# 2e. Packet buffer allocation for the stream must not assert either.
old = (
    "\t\tpkt_rxbuff = sdio_buffer_alloc(MEMSET_REQUIRED);\n"
    "\t\tassert(pkt_rxbuff);\n"
)
new = (
    "\t\tpkt_rxbuff = sdio_buffer_alloc(MEMSET_REQUIRED);\n"
    "\t\tif (!pkt_rxbuff) {\n"
    "\t\t\tESP_LOGE(TAG, \"Failed to allocate %u byte packet buffer\", (unsigned)len);\n"
    "\t\t\treturn ESP_FAIL;\n"
    "\t\t}\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched packet buffer alloc", flush=True)

# 2f. Free the packet buffer if the stream packet does not fit.
old = (
    "\t\tpacket_size = len + offset;\n"
    "\t\tif (packet_size > buf_len) {\n"
    "\t\t\tESP_LOGE(TAG, \"packet size too big for remaining stream data\");\n"
    "\t\t\treturn ESP_FAIL;\n"
    "\t\t}\n"
)
new = (
    "\t\tpacket_size = len + offset;\n"
    "\t\tif (packet_size > buf_len) {\n"
    "\t\t\tESP_LOGE(TAG, \"packet size too big for remaining stream data\");\n"
    "\t\t\tsdio_buffer_free(pkt_rxbuff);\n"
    "\t\t\tpkt_rxbuff = NULL;\n"
    "\t\t\treturn ESP_FAIL;\n"
    "\t\t}\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched stream packet leak", flush=True)

# 9. Do not restart the P4 when an SDIO interrupt-register read fails; retry.
old = (
    "\t\t\tESP_LOGE(TAG, \"failed to read interrupt register\");\n"
    "\n"
    "\t\t\tSDIO_DRV_UNLOCK();\n"
    "\t\t\tESP_LOGI(TAG, \"Host is reseting itself, to avoid any sdio race condition\");\n"
    "\t\t\tg_h.funcs->_h_restart_host();\n"
    "\t\t\tcontinue;\n"
)
new = (
    "\t\t\tESP_LOGE(TAG, \"failed to read interrupt register, retrying\");\n"
    "\n"
    "\t\t\tSDIO_DRV_UNLOCK();\n"
    "\t\t\tg_h.funcs->_h_msleep(50);\n"
    "\t\t\tcontinue;\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched read intr no restart", flush=True)

# 10. Recover from a missed NEW_PACKET interrupt: wait at most 100 ms and,
#     only on timeout, check the pending length instead of sleeping forever.
old = (
    "\t\tres = g_h.funcs->_h_sdio_wait_slave_intr(sdio_handle, HOSTED_BLOCK_MAX);\n"
    "\n"
    "\t\tif (res != ESP_OK) {\n"
    "\t\t\tESP_LOGE(TAG, \"wait_slave_intr error: %d\", res);\n"
    "\t\t\tcontinue;\n"
    "\t\t}\n"
)
new = (
    "\t\tres = g_h.funcs->_h_sdio_wait_slave_intr(sdio_handle, pdMS_TO_TICKS(100));\n"
    "\n"
    "\t\tif (res != ESP_OK) {\n"
    "\t\t\tESP_LOGD(TAG, \"wait_slave_intr: %d, polling pending length\", res);\n"
    "\t\t}\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched bounded read wait", flush=True)

old = "\t\tif (!(BIT(SDIO_INT_NEW_PACKET) & interrupts)) {\n"
new = "\t\tif ((res == ESP_OK) && !(BIT(SDIO_INT_NEW_PACKET) & interrupts)) {\n"
if old in text:
    text = text.replace(old, new, 1)
    print("patched pending length on timeout", flush=True)

# 3. sdio_write_task stale handle: reset tx_needed for every dequeued msg.
old = (
    "\t\tif (g_h.funcs->_h_dequeue_item(to_slave_queue[PRIO_Q_SERIAL], &buf_handle, 0))\n"
    "\t\t\tif (g_h.funcs->_h_dequeue_item(to_slave_queue[PRIO_Q_BT], &buf_handle, 0))\n"
    "\t\t\t\tif (g_h.funcs->_h_dequeue_item(to_slave_queue[PRIO_Q_OTHERS], &buf_handle, 0)) {\n"
    "\t\t\t\t\ttx_needed = 0; /* No Tx msg */\n"
    "\t\t\t\t}\n"
    "\n"
    "\t\tif (tx_needed)\n"
    "\t\t\tlen = buf_handle.payload_len;\n"
)
new = (
    "\t\ttx_needed = 0;\n"
    "\t\tif (g_h.funcs->_h_dequeue_item(to_slave_queue[PRIO_Q_SERIAL], &buf_handle, 0))\n"
    "\t\t\tif (g_h.funcs->_h_dequeue_item(to_slave_queue[PRIO_Q_BT], &buf_handle, 0))\n"
    "\t\t\t\tif (g_h.funcs->_h_dequeue_item(to_slave_queue[PRIO_Q_OTHERS], &buf_handle, 0)) {\n"
    "\t\t\t\t\ttx_needed = 0; /* No Tx msg */\n"
    "\t\t\t\t} else {\n"
    "\t\t\t\t\ttx_needed = 1;\n"
    "\t\t\t\t}\n"
    "\t\t\telse {\n"
    "\t\t\t\ttx_needed = 1;\n"
    "\t\t\t}\n"
    "\t\telse {\n"
    "\t\t\ttx_needed = 1;\n"
    "\t\t}\n"
    "\n"
    "\t\tif (!tx_needed)\n"
    "\t\t\tcontinue; /* spurious semaphore: nothing to send */\n"
    "\n"
    "\t\tlen = buf_handle.payload_len;\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched tx_needed stale handle", flush=True)

# 7. Do not hold the SDIO bus lock while waiting for slave tx buffers,
#    otherwise the read task is starved and the slave queue fills up.
old = (
    "\t\t\t\tif (retry < MAX_WRITE_BUF_RETRIES/2)\n"
    "\t\t\t\t\tg_h.funcs->_h_msleep(1);\n"
)
new = (
    "\t\t\t\tif (retry < MAX_WRITE_BUF_RETRIES/2) {\n"
    "\t\t\t\t\t/* Never hold the SDIO bus lock while waiting:\n"
    "\t\t\t\t\t * the read task must keep draining the slave. */\n"
    "\t\t\t\t\tSDIO_DRV_UNLOCK();\n"
    "\t\t\t\t\tg_h.funcs->_h_msleep(1);\n"
    "\t\t\t\t\tSDIO_DRV_LOCK();\n"
    "\t\t\t\t}\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched busy-wait lock release", flush=True)

# 8a. An unresponsive slave must not restart the P4; drop the packet.
old = (
    "\t\t\t\t\tESP_LOGE(TAG, \"%s: SDIO slave unresponsive, restart host\", __func__);\n"
    "\t\t\t\t\tg_h.funcs->_h_restart_host();\n"
)
new = (
    "\t\t\t\t\tESP_LOGE(TAG, \"%s: SDIO slave unresponsive, dropping tx\", __func__);\n"
    "\t\t\t\t\treturn BUFFER_UNAVAILABLE;\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched unresponsive no restart", flush=True)

# 8b. A failed write must not restart the P4 either; drop the frame.
old = (
    "\t\t\t\t\tSDIO_DRV_UNLOCK();\n"
    "\t\t\t\t\tESP_LOGE(TAG, \"Unrecoverable host sdio state, reset host mcu\");\n"
    "\t\t\t\t\tg_h.funcs->_h_restart_host();\n"
    "\t\t\t\t\tgoto done;\n"
)
new = (
    "\t\t\t\t\tSDIO_DRV_UNLOCK();\n"
    "\t\t\t\t\tESP_LOGE(TAG, \"Unrecoverable host sdio state, dropping frame\");\n"
    "\t\t\t\t\tgoto done;\n"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched write failure no restart", flush=True)

if sdio.exists():
    sdio.write_text(text)

# 3b. rpc_wifi_ap_get_sta_list lives in rpc_wrap.c, not sdio_drv.c.
rpcw = root / "managed_components/espressif__esp_hosted/host/drivers/rpc/wrap/rpc_wrap.c"
rpc_text = rpcw.read_text() if rpcw.exists() else ""

old = (
    "\tsta->num = resp->u.wifi_ap_sta_list.num;\n"
    "\n"
    "\treturn rpc_rsp_callback(resp);\n"
)
new = (
    "\t/* resp is NULL after an RPC timeout; do not dereference it. */\n"
    "\tif (resp && resp->resp_event_status == SUCCESS)\n"
    "\t\tsta->num = resp->u.wifi_ap_sta_list.num;\n"
    "\telse\n"
    "\t\tsta->num = 0;\n"
    "\n"
    "\treturn rpc_rsp_callback(resp);\n"
)
if old in rpc_text:
    rpc_text = rpc_text.replace(old, new, 1)
    print("patched sta list NULL guard (rpc)", flush=True)
elif "do not dereference it" not in rpc_text:
    pass

if rpcw.exists():
    rpcw.write_text(rpc_text)

# 9. Tab5 marker TLV so the host can tell a patched C6 without changing
#    the esp_hosted version (other hosts skip the unknown TLV).
init_h = root / "managed_components/espressif__esp_hosted/common/transport/esp_hosted_transport_init.h"
ih = init_h.read_text() if init_h.exists() else ""
old = "\tESP_PRIV_CAP_EXT, // extended capability (4 bytes)\n} ESP_PRIV_TAG_TYPE;"
new = ("\tESP_PRIV_CAP_EXT, // extended capability (4 bytes)\n"
       "\tESP_PRIV_FW_MARKER = 0x17, // Tab5 patch marker\n"
       "} ESP_PRIV_TAG_TYPE;")
if old in ih:
    ih = ih.replace(old, new, 1)
    init_h.write_text(ih)
    print("patched marker enum", flush=True)

tdrv_text = tdrv.read_text() if tdrv.exists() else ""
marker_done = "hosted_c6_patched" in tdrv_text
if not marker_done:
    old = "static char chip_type = ESP_PRIV_FIRMWARE_CHIP_UNRECOGNIZED;"
    new = ("static char chip_type = ESP_PRIV_FIRMWARE_CHIP_UNRECOGNIZED;\n"
           "bool hosted_c6_patched = false; /* set from the Tab5 marker TLV */")
    if old in tdrv_text:
        tdrv_text = tdrv_text.replace(old, new, 1)
    old = "\tpos = evt_buf;\n\tESP_LOGD(TAG, \"Init event length: %u\", len);"
    new = "\thosted_c6_patched = false;\n\tpos = evt_buf;\n\tESP_LOGD(TAG, \"Init event length: %u\", len);"
    if old in tdrv_text:
        tdrv_text = tdrv_text.replace(old, new, 1)
    old = ("\t\t} else if (*pos == ESP_PRIV_TX_Q_SIZE) {\n"
           "\t\t\tESP_LOGD(TAG, \"slave tx queue size: %u\", *(pos + 2));\n"
           "\t\t} else {")
    new = ("\t\t} else if (*pos == ESP_PRIV_TX_Q_SIZE) {\n"
           "\t\t\tESP_LOGD(TAG, \"slave tx queue size: %u\", *(pos + 2));\n"
           "\t\t} else if (*pos == ESP_PRIV_FW_MARKER) {\n"
           "\t\t\tif (tag_len >= 4 && pos[2] == 'T' && pos[3] == 'B' &&\n"
           "\t\t\t    pos[4] == '5' && pos[5] == 'P') {\n"
           "\t\t\t\thosted_c6_patched = true;\n"
           "\t\t\t\tESP_LOGI(TAG, \"C6 firmware: Tab5 patches detected\");\n"
           "\t\t\t}\n"
           "\t\t} else {")
    if old in tdrv_text:
        tdrv_text = tdrv_text.replace(old, new, 1)
        print("patched marker parser", flush=True)
if tdrv.exists():
    tdrv.write_text(tdrv_text)

# 3b. RX queue backpressure: bounded queue wait, drop and free the DMA
#     buffer instead of blocking the SDIO read task (and never leaking it).
old = (
    "\tg_h.funcs->_h_queue_item(from_slave_queue[pkt_prio], &buf_handle, HOSTED_BLOCK_MAX);\n"
    "\tg_h.funcs->_h_post_semaphore(sem_from_slave_queue);\n"
    "\n"
    "\treturn ESP_OK;\n"
    "}"
)
new = (
    "\tif (g_h.funcs->_h_queue_item(from_slave_queue[pkt_prio], &buf_handle,\n"
    "\t\t\tpdMS_TO_TICKS(50)) != RET_OK) {\n"
    "\t\t/* The queue is full: never block the SDIO read task forever on it\n"
    "\t\t * (that stalls the link) and never leak the DMA buffer either. */\n"
    "\t\tESP_LOGD(TAG, \"rx queue full, dropping %u byte frame\", (unsigned)len);\n"
    "\t\tsdio_buffer_free(rxbuff);\n"
    "\t\treturn ESP_FAIL;\n"
    "\t}\n"
    "\tg_h.funcs->_h_post_semaphore(sem_from_slave_queue);\n"
    "\n"
    "\treturn ESP_OK;\n"
    "}"
)
if old in text:
    text = text.replace(old, new, 1)
    print("patched rx queue backpressure", flush=True)

# 4. TX allocation failure must not assert (mempool OOM under load).
tdrv_text = tdrv.read_text() if tdrv.exists() else ""

for iface in ("STA", "AP"):
    old = (
        "\tcopy_buff = mempool_alloc(((struct mempool*)chan_arr[ESP_%s_IF]->memp), MAX_TRANSPORT_BUFFER_SIZE, true);\n"
        "\tassert(copy_buff);\n" % iface
    )
    new = (
        "\tcopy_buff = mempool_alloc(((struct mempool*)chan_arr[ESP_%s_IF]->memp), MAX_TRANSPORT_BUFFER_SIZE, true);\n"
        "\tif (!copy_buff) {\n"
        "\t\t/* Out of DMA memory: let lwIP drop the frame and retransmit\n"
        "\t\t * instead of aborting the router. */\n"
        "\t\tESP_LOGE(TAG, \"%s tx: no buffer for %%u bytes\", (unsigned)len);\n"
        "\t\treturn ESP_ERR_NO_MEM;\n"
        "\t}\n" % (iface, iface.lower())
    )
    if old in tdrv_text:
        tdrv_text = tdrv_text.replace(old, new, 1)
        print("patched %s tx alloc" % iface, flush=True)

if tdrv.exists():
    tdrv.write_text(tdrv_text)

# 5. OTA the coprocessor from a local buffer (no HTTP), used by the Tab5
#    boot-time auto-patch of an unpatched 1.4.1 C6.
api = root / "managed_components/espressif__esp_hosted/host/api/include/esp_hosted_api.h"
wrap = root / "managed_components/espressif__esp_hosted/host/drivers/rpc/wrap/rpc_wrap.c"
api_text = api.read_text() if api.exists() else ""
old = "esp_err_t esp_hosted_slave_ota(const char* image_url);"
new = (old + "\n/* OTA from a local buffer (no HTTP): used by the Tab5 auto-patch. */\n"
       "esp_err_t esp_hosted_slave_ota_buf(const uint8_t *data, size_t len);")
if old in api_text and "esp_hosted_slave_ota_buf" not in api_text:
    api.write_text(api_text.replace(old, new, 1))
    print("patched slave ota api", flush=True)

wrap_text = wrap.read_text() if wrap.exists() else ""
if wrap_text and "esp_hosted_slave_ota_buf" not in wrap_text:
    wrap_text += """

/* Update the coprocessor from a local buffer, without HTTP. Chunks are
 * written through the same RPC path used by the URL updater. */
esp_err_t esp_hosted_slave_ota_buf(const uint8_t *data, size_t len)
{
\tif (!data || !len)
\t\treturn ESP_ERR_INVALID_ARG;

\tif (rpc_ota_begin())
\t\treturn ESP_FAIL;

\tsize_t off = 0;
\twhile (off < len) {
\t\tsize_t n = len - off;
\t\tif (n > CHUNK_SIZE)
\t\t\tn = CHUNK_SIZE;
\t\tif (rpc_ota_write((uint8_t *)(data + off), (uint32_t)n)) {
\t\t\tESP_LOGE(OTA_TAG, "buffer OTA write failed");
\t\t\treturn ESP_FAIL;
\t\t}
\t\toff += n;
\t}
\tif (rpc_ota_end())
\t\treturn ESP_FAIL;

\tESP_LOGW(OTA_TAG, "Slave OTA from flash complete, restarting host");
\tsleep(5);
\tesp_restart();
\treturn ESP_OK;
}
"""
    wrap.write_text(wrap_text)
    print("patched slave ota buf", flush=True)

sys.exit(0)
