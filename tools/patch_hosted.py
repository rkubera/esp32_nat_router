#!/usr/bin/env python3
"""Robustness fixes for the managed esp_hosted 1.4.0 component.

The component is re-downloaded by the component manager, so these fixes
are re-applied on every configure.

1. sdio_process_rx() freed copy_payload when the rx callback returned an
   error, but the callback (wlanif_input) already frees buff_to_free on
   every path, including failure. That double free corrupted the heap.
2. All rx buffer allocations asserted on failure and restarted the board.
   Preallocate the streaming buffers up front and, if an allocation still
   fails, drop the frame instead of aborting.
"""
import sys
from pathlib import Path

root = Path(__file__).resolve().parent.parent
sdio = root / "managed_components/espressif__esp_hosted/host/drivers/transport/sdio/sdio_drv.c"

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
    "\t(void)sdio_rx_get_buffer(MAX_TRANSPORT_BUFFER_SIZE);\n"
    "\tdouble_buf.write_index = 1;\n"
    "\t(void)sdio_rx_get_buffer(MAX_TRANSPORT_BUFFER_SIZE);\n"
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

if sdio.exists():
    sdio.write_text(text)

sys.exit(0)
