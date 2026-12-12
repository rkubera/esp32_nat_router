#include "tab5_zxing.h"
#include "ReadBarcode.h"
#include <cstring>
#include <exception>

extern "C" int tab5_zxing_decode(const uint8_t *lum, int width, int height, char *out, size_t out_len)
{
    if (lum == nullptr || out == nullptr || out_len == 0) {
        return 0;
    }
    try {
        auto hints = ZXing::DecodeHints()
                         .setFormats(ZXing::BarcodeFormat::QRCode)
                         .setTryRotate(true)
                         .setTryHarder(true);
        ZXing::ImageView image(lum, width, height, ZXing::ImageFormat::Lum);
        auto results = ZXing::ReadBarcodes(image, hints);
        for (const auto &r : results) {
            auto text = r.text();
            size_t len = text.size();
            if (len >= out_len) {
                len = out_len - 1;
            }
            memcpy(out, text.data(), len);
            out[len] = '\0';
            return (int)len;
        }
    } catch (const std::exception &) {
        return 0;
    } catch (...) {
        return 0;
    }
    return 0;
}
