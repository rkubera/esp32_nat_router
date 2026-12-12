#!/usr/bin/env python3
"""Robustness patches for the managed esp_hosted component.

1. rpc_wifi_ap_get_sta_list() dereferenced resp unconditionally; after an RPC
   timeout resp is NULL and the calling task died with a load access fault.
2. sdio_rx_get_buffer() asserted when the DMA buffer allocation failed. Wait
   for memory and retry instead of aborting the whole router.

Idempotent; run from CMake on every configure (managed_components is not in
git and is re-downloaded by the component manager).
"""
import sys
from pathlib import Path

root = Path(__file__).resolve().parent.parent
host = root / "managed_components/espressif__esp_hosted/host"


def patch_rpc() -> None:
    src = host / "drivers/rpc/wrap/rpc_wrap.c"
    if not src.exists():
        return
    text = src.read_text()
    old = (
        "\tsta->num = resp->u.wifi_ap_sta_list.num;\n\n"
        "\treturn rpc_rsp_callback(resp);"
    )
    new = (
        "\tif (resp && resp->resp_event_status == SUCCESS) {\n"
        "\t\tsta->num = resp->u.wifi_ap_sta_list.num;\n"
        "\t} else {\n"
        "\t\tsta->num = 0;\n"
        "\t}\n\n"
        "\treturn rpc_rsp_callback(resp);"
    )
    if old in text:
        src.write_text(text.replace(old, new, 1))
        print("patched", src)


def patch_sdio() -> None:
    src = host / "drivers/transport/sdio/sdio_drv.c"
    if not src.exists():
        return
    text = src.read_text()
    old = "\t\t*buf = (uint8_t *)MEM_ALLOC(len);\n\t\tassert(*buf);\n"
    new = (
        "\t\twhile (*buf == NULL) {\n"
        "\t\t\t*buf = (uint8_t *)MEM_ALLOC(len);\n"
        "\t\t\tif (*buf == NULL) {\n"
        "\t\t\t\tESP_LOGE(TAG, \"SDIO rx alloc %u failed, waiting\", (unsigned)len);\n"
        "\t\t\t\tvTaskDelay(pdMS_TO_TICKS(10));\n"
        "\t\t\t}\n"
        "\t\t}\n"
    )
    if old in text:
        text = text.replace(old, new, 1)
        src.write_text(text)
        print("patched", src)


patch_rpc()
patch_sdio()
sys.exit(0)
