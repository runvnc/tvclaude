#include "qrcode.h"

#include <algorithm>
#include <cstdlib>
#include <limits>

namespace {

struct QrVersionInfo {
    int version;
    int totalCodewords;
    int ecCodewordsPerBlock;
    int numBlocks;
    int alignmentPos; // 0 if none (V1), otherwise the non-finder center coordinate (both x and y)
};

// ISO/IEC 18004 parameters for Versions 1..6, Error Correction Level L.
// Data capacity (codewords) = totalCodewords - ecCodewordsPerBlock * numBlocks.
// Max byte-mode length = floor((dataCodewords * 8 - 12) / 8) = dataCodewords - 2.
constexpr QrVersionInfo kQrVersionTable[] = {
    {1,  26,  7, 1,  0}, // 19 data codewords, max  17 bytes
    {2,  44, 10, 1, 18}, // 34 data codewords, max  32 bytes
    {3,  70, 15, 1, 22}, // 55 data codewords, max  53 bytes
    {4, 100, 20, 1, 26}, // 80 data codewords, max  78 bytes
    {5, 134, 26, 1, 30}, // 108 data codewords, max 106 bytes
    {6, 172, 18, 2, 34}, // 136 data codewords (2x68), max 134 bytes
};

// GF(256) multiplication with primitive polynomial x^8 + x^4 + x^3 + x^2 + 1 (0x11D).
uint8_t qrGfMul(uint8_t x, uint8_t y) {
    uint8_t z = 0;
    for (int i = 7; i >= 0; --i) {
        z = static_cast<uint8_t>((z << 1) ^ ((z >> 7) * 0x11D));
        z ^= static_cast<uint8_t>(((y >> i) & 1) * x);
    }
    return z;
}

std::vector<uint8_t> qrRsComputeGenerator(int degree) {
    // Coefficients for x^(degree-1) down to x^0; leading x^degree term (1) is implicit.
    std::vector<uint8_t> gen(static_cast<size_t>(degree), 0);
    gen[static_cast<size_t>(degree - 1)] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; ++i) {
        for (int j = 0; j < degree; ++j) {
            gen[static_cast<size_t>(j)] = qrGfMul(gen[static_cast<size_t>(j)], root);
            if (j + 1 < degree)
                gen[static_cast<size_t>(j)] ^= gen[static_cast<size_t>(j + 1)];
        }
        root = qrGfMul(root, 2);
    }
    return gen;
}

std::vector<uint8_t> qrRsComputeRemainder(const uint8_t *data, size_t dataLen,
                                          const std::vector<uint8_t> &gen) {
    const size_t ecLen = gen.size();
    std::vector<uint8_t> rem(ecLen, 0);
    for (size_t i = 0; i < dataLen; ++i) {
        const uint8_t factor = static_cast<uint8_t>(data[i] ^ rem[0]);
        for (size_t j = 0; j + 1 < ecLen; ++j)
            rem[j] = rem[j + 1];
        rem[ecLen - 1] = 0;
        for (size_t j = 0; j < ecLen; ++j)
            rem[j] ^= qrGfMul(gen[j], factor);
    }
    return rem;
}

void qrAppendBits(std::vector<uint8_t> &bitStream, uint32_t value, int bitCount) {
    for (int i = bitCount - 1; i >= 0; --i)
        bitStream.push_back(static_cast<uint8_t>((value >> i) & 1));
}

std::vector<uint8_t> qrBuildCodewords(const std::string &text, const QrVersionInfo &info) {
    const int dataCodewords = info.totalCodewords - info.ecCodewordsPerBlock * info.numBlocks;
    const size_t dataBitsCapacity = static_cast<size_t>(dataCodewords) * 8;

    std::vector<uint8_t> bits;
    bits.reserve(dataBitsCapacity);

    // Byte mode indicator (0100) + 8-bit character count (valid for V1..V9).
    qrAppendBits(bits, 0x4, 4);
    qrAppendBits(bits, static_cast<uint32_t>(text.size()), 8);
    for (unsigned char ch : text)
        qrAppendBits(bits, ch, 8);

    // Terminator: up to 4 zero bits.
    const size_t terminatorBits = std::min<size_t>(4, dataBitsCapacity - bits.size());
    qrAppendBits(bits, 0, static_cast<int>(terminatorBits));

    // Pad with zero bits to next byte boundary.
    while ((bits.size() % 8) != 0)
        bits.push_back(0);

    // Pack bits into data codewords.
    std::vector<uint8_t> data;
    data.reserve(static_cast<size_t>(dataCodewords));
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t byte = 0;
        for (size_t b = 0; b < 8; ++b)
            byte = static_cast<uint8_t>((byte << 1) | bits[i + b]);
        data.push_back(byte);
    }

    // Pad remaining capacity with alternating 0xEC, 0x11 codewords.
    constexpr uint8_t kPadBytes[2] = {0xEC, 0x11};
    size_t padIdx = 0;
    while (data.size() < static_cast<size_t>(dataCodewords)) {
        data.push_back(kPadBytes[padIdx]);
        padIdx ^= 1;
    }

    // Split into blocks (all equal-sized for V1..V6 Level L), compute EC, and interleave.
    const int numBlocks = info.numBlocks;
    const int blockDataLen = dataCodewords / numBlocks;
    const int ecLen = info.ecCodewordsPerBlock;
    const std::vector<uint8_t> gen = qrRsComputeGenerator(ecLen);

    std::vector<std::vector<uint8_t>> ecBlocks(static_cast<size_t>(numBlocks));
    for (int b = 0; b < numBlocks; ++b) {
        const uint8_t *blockPtr = data.data() + static_cast<size_t>(b * blockDataLen);
        ecBlocks[static_cast<size_t>(b)] =
            qrRsComputeRemainder(blockPtr, static_cast<size_t>(blockDataLen), gen);
    }

    std::vector<uint8_t> interleaved;
    interleaved.reserve(static_cast<size_t>(info.totalCodewords));
    for (int i = 0; i < blockDataLen; ++i) {
        for (int b = 0; b < numBlocks; ++b)
            interleaved.push_back(data[static_cast<size_t>(b * blockDataLen + i)]);
    }
    for (int i = 0; i < ecLen; ++i) {
        for (int b = 0; b < numBlocks; ++b)
            interleaved.push_back(ecBlocks[static_cast<size_t>(b)][static_cast<size_t>(i)]);
    }
    return interleaved;
}

void qrSetFunctionModule(QrCode &qr, std::vector<uint8_t> &isFunc, int x, int y, bool dark) {
    const size_t idx = static_cast<size_t>(y * qr.size + x);
    qr.modules[idx] = dark ? 1 : 0;
    isFunc[idx] = 1;
}

void qrDrawFinderPattern(QrCode &qr, std::vector<uint8_t> &isFunc, int centerX, int centerY) {
    for (int dy = -4; dy <= 4; ++dy) {
        for (int dx = -4; dx <= 4; ++dx) {
            const int x = centerX + dx;
            const int y = centerY + dy;
            if (x < 0 || y < 0 || x >= qr.size || y >= qr.size)
                continue;
            const int dist = std::max(std::abs(dx), std::abs(dy));
            const bool dark = (dist != 2 && dist != 4);
            qrSetFunctionModule(qr, isFunc, x, y, dark);
        }
    }
}

void qrDrawAlignmentPattern(QrCode &qr, std::vector<uint8_t> &isFunc, int centerX, int centerY) {
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            const int dist = std::max(std::abs(dx), std::abs(dy));
            qrSetFunctionModule(qr, isFunc, centerX + dx, centerY + dy, dist != 1);
        }
    }
}

void qrDrawFormatBits(QrCode &qr, std::vector<uint8_t> &isFunc, int mask) {
    // EC Level L = 01 (binary), 3-bit mask pattern.
    const uint32_t data = static_cast<uint32_t>((1 << 3) | (mask & 7));
    uint32_t rem = data;
    for (int i = 0; i < 10; ++i)
        rem = (rem << 1) ^ ((rem >> 9) * 0x537U);
    const uint32_t bits = ((data << 10) | rem) ^ 0x5412U;

    const int size = qr.size;

    // Primary copy around top-left finder pattern.
    for (int i = 0; i <= 5; ++i)
        qrSetFunctionModule(qr, isFunc, 8, i, ((bits >> i) & 1U) != 0);
    qrSetFunctionModule(qr, isFunc, 8, 7, ((bits >> 6) & 1U) != 0);
    qrSetFunctionModule(qr, isFunc, 8, 8, ((bits >> 7) & 1U) != 0);
    qrSetFunctionModule(qr, isFunc, 7, 8, ((bits >> 8) & 1U) != 0);
    for (int i = 9; i < 15; ++i)
        qrSetFunctionModule(qr, isFunc, 14 - i, 8, ((bits >> i) & 1U) != 0);

    // Secondary copy split between top-right and bottom-left finder patterns.
    for (int i = 0; i < 8; ++i)
        qrSetFunctionModule(qr, isFunc, size - 1 - i, 8, ((bits >> i) & 1U) != 0);
    for (int i = 8; i < 15; ++i)
        qrSetFunctionModule(qr, isFunc, 8, size - 15 + i, ((bits >> i) & 1U) != 0);
}

void qrDrawFunctionPatterns(QrCode &qr, std::vector<uint8_t> &isFunc, const QrVersionInfo &info) {
    const int size = qr.size;

    // Timing patterns.
    for (int i = 0; i < size; ++i) {
        qrSetFunctionModule(qr, isFunc, i, 6, (i % 2) == 0);
        qrSetFunctionModule(qr, isFunc, 6, i, (i % 2) == 0);
    }

    // Three finder patterns with 1-module light separators.
    qrDrawFinderPattern(qr, isFunc, 3, 3);
    qrDrawFinderPattern(qr, isFunc, size - 4, 3);
    qrDrawFinderPattern(qr, isFunc, 3, size - 4);

    // Alignment pattern for V2..V6 (coords {6, alignPos}, skipping the three finder corners).
    if (info.alignmentPos != 0)
        qrDrawAlignmentPattern(qr, isFunc, info.alignmentPos, info.alignmentPos);

    // Fixed dark module at (8, 4*V + 9).
    qrSetFunctionModule(qr, isFunc, 8, 4 * info.version + 9, true);

    // Reserve format information areas (filled with dummy mask 0 for now).
    qrDrawFormatBits(qr, isFunc, 0);
}

void qrPlaceCodewords(QrCode &qr, const std::vector<uint8_t> &isFunc,
                      const std::vector<uint8_t> &codewords) {
    const int size = qr.size;
    const size_t totalBits = codewords.size() * 8;
    size_t bitIndex = 0;

    for (int right = size - 1; right >= 1; right -= 2) {
        if (right == 6)
            right = 5;
        const bool upward = (((right + 1) & 2) == 0);
        for (int vert = 0; vert < size; ++vert) {
            const int y = upward ? (size - 1 - vert) : vert;
            for (int j = 0; j < 2; ++j) {
                const int x = right - j;
                const size_t idx = static_cast<size_t>(y * size + x);
                if (isFunc[idx])
                    continue;
                uint8_t dark = 0;
                if (bitIndex < totalBits) {
                    dark = static_cast<uint8_t>(
                        (codewords[bitIndex >> 3] >> (7 - (bitIndex & 7))) & 1U);
                    ++bitIndex;
                }
                qr.modules[idx] = dark;
            }
        }
    }
}

bool qrMaskPredicate(int mask, int x, int y) {
    switch (mask) {
    case 0: return ((x + y) % 2) == 0;
    case 1: return (y % 2) == 0;
    case 2: return (x % 3) == 0;
    case 3: return ((x + y) % 3) == 0;
    case 4: return ((y / 2 + x / 3) % 2) == 0;
    case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
    case 6: return (((x * y) % 2 + (x * y) % 3) % 2) == 0;
    case 7: return (((x + y) % 2 + (x * y) % 3) % 2) == 0;
    default: return false;
    }
}

void qrApplyMask(QrCode &qr, const std::vector<uint8_t> &isFunc, int mask) {
    const int size = qr.size;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const size_t idx = static_cast<size_t>(y * size + x);
            if (!isFunc[idx] && qrMaskPredicate(mask, x, y))
                qr.modules[idx] ^= 1;
        }
    }
}

int qrCountFinderLike(const std::vector<uint8_t> &line) {
    static constexpr uint8_t kPatA[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
    static constexpr uint8_t kPatB[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
    int hits = 0;
    const size_t n = line.size();
    for (size_t i = 0; i + 11 <= n; ++i) {
        bool matchA = true;
        bool matchB = true;
        for (size_t k = 0; k < 11; ++k) {
            const uint8_t v = line[i + k];
            if (v != kPatA[k])
                matchA = false;
            if (v != kPatB[k])
                matchB = false;
            if (!matchA && !matchB)
                break;
        }
        if (matchA)
            ++hits;
        if (matchB)
            ++hits;
    }
    return hits;
}

int qrComputePenalty(const QrCode &qr) {
    const int size = qr.size;
    int penalty = 0;

    // Rule N1 (runs >= 5) and Rule N3 (finder-like patterns with 4-module light quiet margin).
    std::vector<uint8_t> padded(static_cast<size_t>(size + 8), 0);
    for (int i = 0; i < size; ++i) {
        // Row i.
        int runColor = qr.modules[static_cast<size_t>(i * size)];
        int runLen = 1;
        padded[4] = static_cast<uint8_t>(runColor);
        for (int x = 1; x < size; ++x) {
            const int c = qr.modules[static_cast<size_t>(i * size + x)];
            padded[static_cast<size_t>(x + 4)] = static_cast<uint8_t>(c);
            if (c == runColor) {
                ++runLen;
            } else {
                if (runLen >= 5)
                    penalty += 3 + (runLen - 5);
                runColor = c;
                runLen = 1;
            }
        }
        if (runLen >= 5)
            penalty += 3 + (runLen - 5);
        penalty += 40 * qrCountFinderLike(padded);

        // Column i.
        runColor = qr.modules[static_cast<size_t>(i)];
        runLen = 1;
        padded[4] = static_cast<uint8_t>(runColor);
        for (int y = 1; y < size; ++y) {
            const int c = qr.modules[static_cast<size_t>(y * size + i)];
            padded[static_cast<size_t>(y + 4)] = static_cast<uint8_t>(c);
            if (c == runColor) {
                ++runLen;
            } else {
                if (runLen >= 5)
                    penalty += 3 + (runLen - 5);
                runColor = c;
                runLen = 1;
            }
        }
        if (runLen >= 5)
            penalty += 3 + (runLen - 5);
        penalty += 40 * qrCountFinderLike(padded);
    }

    // Rule N2: 2x2 blocks of identical color.
    for (int y = 0; y + 1 < size; ++y) {
        for (int x = 0; x + 1 < size; ++x) {
            const uint8_t c = qr.modules[static_cast<size_t>(y * size + x)];
            if (c == qr.modules[static_cast<size_t>(y * size + x + 1)] &&
                c == qr.modules[static_cast<size_t>((y + 1) * size + x)] &&
                c == qr.modules[static_cast<size_t>((y + 1) * size + x + 1)]) {
                penalty += 3;
            }
        }
    }

    // Rule N4: balance of dark vs light modules.
    int darkCount = 0;
    const int totalModules = size * size;
    for (uint8_t m : qr.modules) {
        if (m != 0)
            ++darkCount;
    }
    const int k = std::abs(darkCount * 20 - totalModules * 10) / totalModules;
    penalty += k * 10;

    return penalty;
}

} // namespace

QrCode encodeQrCode(const std::string &text) {
    const QrVersionInfo *chosen = nullptr;
    for (const QrVersionInfo &info : kQrVersionTable) {
        const int dataCodewords = info.totalCodewords - info.ecCodewordsPerBlock * info.numBlocks;
        const size_t maxBytes = static_cast<size_t>(dataCodewords - 2);
        if (text.size() <= maxBytes) {
            chosen = &info;
            break;
        }
    }
    if (!chosen)
        return QrCode{};

    const int size = 4 * chosen->version + 17;
    QrCode qr;
    qr.size = size;
    qr.modules.assign(static_cast<size_t>(size * size), 0);
    std::vector<uint8_t> isFunc(static_cast<size_t>(size * size), 0);

    const std::vector<uint8_t> codewords = qrBuildCodewords(text, *chosen);
    qrDrawFunctionPatterns(qr, isFunc, *chosen);
    qrPlaceCodewords(qr, isFunc, codewords);

    int bestMask = 0;
    int bestPenalty = std::numeric_limits<int>::max();
    for (int mask = 0; mask < 8; ++mask) {
        qrApplyMask(qr, isFunc, mask);
        qrDrawFormatBits(qr, isFunc, mask);
        const int penalty = qrComputePenalty(qr);
        if (penalty < bestPenalty) {
            bestPenalty = penalty;
            bestMask = mask;
        }
        qrApplyMask(qr, isFunc, mask); // XOR is self-inverse; restore unmasked data.
    }

    qrApplyMask(qr, isFunc, bestMask);
    qrDrawFormatBits(qr, isFunc, bestMask);
    return qr;
}

std::vector<std::string> renderQrHalfBlocks(const QrCode &qr, int quietZone, bool invert) {
    if (qr.size <= 0)
        return {};
    if (quietZone < 0)
        quietZone = 0;

    const int total = qr.size + 2 * quietZone;
    std::vector<std::string> lines;
    lines.reserve(static_cast<size_t>((total + 1) / 2));

    for (int y = 0; y < total; y += 2) {
        std::string line;
        line.reserve(static_cast<size_t>(total) * 3);
        for (int x = 0; x < total; ++x) {
            const bool topDark = qr.get(x - quietZone, y - quietZone);
            const bool botDark = (y + 1 < total) ? qr.get(x - quietZone, y + 1 - quietZone) : false;
            const bool top = invert ? !topDark : topDark;
            const bool bot = invert ? !botDark : botDark;

            if (top && bot)
                line.append("\xE2\x96\x88"); // █
            else if (top)
                line.append("\xE2\x96\x80"); // ▀
            else if (bot)
                line.append("\xE2\x96\x84"); // ▄
            else
                line.push_back(' ');
        }
        lines.push_back(std::move(line));
    }
    return lines;
}
