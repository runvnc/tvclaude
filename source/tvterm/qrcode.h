#ifndef TVTERM_QRCODE_H
#define TVTERM_QRCODE_H

#include <cstdint>
#include <string>
#include <vector>

struct QrCode {
    int size = 0;
    std::vector<uint8_t> modules; // size * size, 1 = dark, 0 = light
    bool get(int x, int y) const {
        return x >= 0 && y >= 0 && x < size && y < size && modules[y * size + x] != 0;
    }
};

QrCode encodeQrCode(const std::string &text);

// Renders the QR code as UTF-8 half-block lines (using ▀, ▄, █, ' ')
// with a quiet zone of `quietZone` light modules around all 4 sides.
// If invert == false: dark module = foreground pixel (█/▀/▄), light module = space (best for dark-on-light dialog).
// If invert == true: light module = foreground pixel (█/▀/▄), dark module = space (best for light-on-dark dialog).
std::vector<std::string> renderQrHalfBlocks(const QrCode &qr, int quietZone = 2, bool invert = false);

#endif
