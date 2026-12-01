#include "session/CursorClassifier.h"

#include <QColor>

#include <algorithm>
#include <cmath>
#include <vector>

namespace duoguac {

CursorClassifier::Classification CursorClassifier::classifyAlphaMask(
    const uint8_t* alphaMask,
    int width,
    int height,
    int hotspotX,
    int hotspotY)
{
    if (alphaMask == nullptr || width <= 0 || height <= 0) {
        return {CursorClass::Unknown, 0.0};
    }

    auto isOpaque = [&](int x, int y) -> bool {
        return alphaMask[y * width + x] >= 128;
    };

    int minX = width;
    int maxX = -1;
    int minY = height;
    int maxY = -1;
    int opaqueCount = 0;

    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            if (isOpaque(x, y)) {
                ++opaqueCount;
                minX = std::min(minX, x);
                maxX = std::max(maxX, x);
                minY = std::min(minY, y);
                maxY = std::max(maxY, y);
            }
        }
    }

    if (opaqueCount < 8 || maxX < minX || maxY < minY) {
        return {CursorClass::Unknown, 0.0};
    }

    const int bw = maxX - minX + 1;
    const int bh = maxY - minY + 1;
    if (bw < 2 || bh < 2 || std::max(bw, bh) < 6) {
        return {CursorClass::Unknown, 0.0};
    }

    const double aspect = static_cast<double>(bw) / static_cast<double>(bh);
    const double fillRatio = static_cast<double>(opaqueCount) / static_cast<double>(bw * bh);

    std::vector<int> rowW(static_cast<size_t>(bh), 0);
    std::vector<int> colH(static_cast<size_t>(bw), 0);
    std::vector<int> rowFirstX(static_cast<size_t>(bh), bw);

    int matchesH = 0;
    int unionH = 0;
    int matchesV = 0;
    int unionV = 0;

    for (int r = 0; r < bh; ++r) {
        for (int c = 0; c < bw; ++c) {
            const bool a = isOpaque(minX + c, minY + r);
            if (a) {
                ++rowW[static_cast<size_t>(r)];
                ++colH[static_cast<size_t>(c)];
                if (c < rowFirstX[static_cast<size_t>(r)]) {
                    rowFirstX[static_cast<size_t>(r)] = c;
                }
            }
            const bool mh = isOpaque(minX + (bw - 1 - c), minY + r);
            if (a && mh) {
                ++matchesH;
            }
            if (a || mh) {
                ++unionH;
            }
            const bool mv = isOpaque(minX + c, minY + (bh - 1 - r));
            if (a && mv) {
                ++matchesV;
            }
            if (a || mv) {
                ++unionV;
            }
        }
    }

    const double symH = unionH > 0 ? static_cast<double>(matchesH) / static_cast<double>(unionH) : 0.0;
    const double symV = unionV > 0 ? static_cast<double>(matchesV) / static_cast<double>(unionV) : 0.0;

    const double hx = std::clamp(
        static_cast<double>(hotspotX - minX) / static_cast<double>(std::max(1, bw - 1)),
        0.0,
        1.0);
    const double hy = std::clamp(
        static_cast<double>(hotspotY - minY) / static_cast<double>(std::max(1, bh - 1)),
        0.0,
        1.0);

    auto meanRange = [](const std::vector<int>& v, int start, int endExclusive) -> double {
        const int s = std::clamp(start, 0, static_cast<int>(v.size()));
        const int e = std::clamp(endExclusive, s, static_cast<int>(v.size()));
        if (e <= s) {
            return 0.0;
        }
        double sum = 0.0;
        for (int i = s; i < e; ++i) {
            sum += static_cast<double>(v[static_cast<size_t>(i)]);
        }
        return sum / static_cast<double>(e - s);
    };

    auto maxRange = [](const std::vector<int>& v, int start, int endExclusive) -> int {
        const int s = std::clamp(start, 0, static_cast<int>(v.size()));
        const int e = std::clamp(endExclusive, s, static_cast<int>(v.size()));
        int m = 0;
        for (int i = s; i < e; ++i) {
            m = std::max(m, v[static_cast<size_t>(i)]);
        }
        return m;
    };

    const int midRowStart = static_cast<int>(std::floor(0.30 * bh));
    const int midRowEnd = std::min(bh, std::max(midRowStart + 1, static_cast<int>(std::ceil(0.70 * bh))));
    const double midRowMean = meanRange(rowW, midRowStart, midRowEnd);

    const int topBandEnd = std::min(bh, std::max(1, static_cast<int>(std::ceil(0.35 * bh))));
    const int topBandMax = maxRange(rowW, 0, topBandEnd);

    const int botBandStart = std::min(bh - 1, static_cast<int>(std::floor(0.65 * bh)));
    const int botBandMax = maxRange(rowW, botBandStart, bh);

    const int midColStart = static_cast<int>(std::floor(0.30 * bw));
    const int midColEnd = std::min(bw, std::max(midColStart + 1, static_cast<int>(std::ceil(0.70 * bw))));
    const double midColMean = meanRange(colH, midColStart, midColEnd);

    const int leftBandEnd = std::min(bw, std::max(1, static_cast<int>(std::ceil(0.35 * bw))));
    const int leftBandMax = maxRange(colH, 0, leftBandEnd);

    const int rightBandStart = std::min(bw - 1, static_cast<int>(std::floor(0.65 * bw)));
    const int rightBandMax = maxRange(colH, rightBandStart, bw);

    // 1. ResizeH
    if (aspect >= 1.25
        && symH >= 0.75
        && symV >= 0.75
        && static_cast<double>(leftBandMax) >= 1.6 * midColMean
        && static_cast<double>(rightBandMax) >= 1.6 * midColMean
        && static_cast<double>(colH[0]) <= 0.55 * static_cast<double>(leftBandMax)
        && static_cast<double>(colH[static_cast<size_t>(bw - 1)]) <= 0.55 * static_cast<double>(rightBandMax)) {
        const double conf = std::min(0.99, 0.50 + 0.25 * symH + 0.24 * symV);
        return {CursorClass::ResizeH, conf};
    }

    // 2. ResizeV
    if (aspect <= 0.80
        && symH >= 0.75
        && symV >= 0.75
        && static_cast<double>(topBandMax) >= 1.6 * midRowMean
        && static_cast<double>(botBandMax) >= 1.6 * midRowMean
        && static_cast<double>(rowW[0]) <= 0.55 * static_cast<double>(topBandMax)
        && static_cast<double>(rowW[static_cast<size_t>(bh - 1)]) <= 0.55 * static_cast<double>(botBandMax)) {
        const double conf = std::min(0.99, 0.50 + 0.25 * symH + 0.24 * symV);
        return {CursorClass::ResizeV, conf};
    }

    // 3. IBeam
    if (aspect <= 0.70 && symH >= 0.75 && symV >= 0.75) {
        const bool flatSerif = static_cast<double>(topBandMax) >= 1.6 * midRowMean
            && static_cast<double>(botBandMax) >= 1.6 * midRowMean
            && static_cast<double>(rowW[0]) >= 0.60 * static_cast<double>(topBandMax)
            && static_cast<double>(rowW[static_cast<size_t>(bh - 1)]) >= 0.60 * static_cast<double>(botBandMax);
        const int maxRowW = maxRange(rowW, 0, bh);
        const bool thinBar = aspect <= 0.35 && maxRowW <= 4 && fillRatio >= 0.55;
        if (flatSerif || thinBar) {
            const double conf = std::min(0.99, 0.50 + 0.25 * symH + 0.24 * symV);
            return {CursorClass::IBeam, conf};
        }
    }

    // 4. Arrow
    {
        const int straightRows = std::min(bh, std::max(3, static_cast<int>(std::floor(0.60 * bh))));
        int straightHits = 0;
        for (int r = 0; r < straightRows; ++r) {
            if (rowFirstX[static_cast<size_t>(r)] <= 1) {
                ++straightHits;
            }
        }
        const double leftStraightness = static_cast<double>(straightHits) / static_cast<double>(straightRows);
        if (hx <= 0.25
            && hy <= 0.25
            && symH < 0.70
            && symV < 0.70
            && rowW[0] <= 3
            && midRowMean >= 1.5 * static_cast<double>(rowW[0])
            && leftStraightness >= 0.75) {
            const double conf = std::min(0.98, 0.55 + 0.35 * leftStraightness + 0.08 * (1.0 - symH));
            return {CursorClass::Arrow, conf};
        }
    }

    // 5. Hand
    {
        const int fingerEnd = std::min(bh, std::max(2, static_cast<int>(std::floor(0.35 * bh))));
        const int palmStart = std::min(bh - 1, static_cast<int>(std::floor(0.45 * bh)));
        const int palmEnd = std::min(bh, std::max(palmStart + 1, static_cast<int>(std::floor(0.85 * bh))));
        const double fingerMean = meanRange(rowW, 0, fingerEnd);
        const double palmMean = meanRange(rowW, palmStart, palmEnd);
        if (hx >= 0.18
            && hx <= 0.70
            && hy <= 0.25
            && symV < 0.70
            && fingerMean <= 0.42 * static_cast<double>(bw)
            && palmMean >= 1.75 * fingerMean
            && palmMean >= 0.55 * static_cast<double>(bw)) {
            const double ratioTerm = std::min(1.0, (palmMean / std::max(1.0, fingerMean) - 1.5) / 2.0);
            const double conf = std::min(0.97, 0.65 + 0.25 * ratioTerm + 0.07 * (1.0 - symV));
            return {CursorClass::Hand, conf};
        }
    }

    return {CursorClass::Unknown, 0.0};
}

CursorClassifier::Classification CursorClassifier::classifyImage(
    const QImage& image,
    int hotspotX,
    int hotspotY)
{
    if (image.isNull() || image.width() <= 0 || image.height() <= 0) {
        return {CursorClass::Unknown, 0.0};
    }

    const QImage argb = (image.format() == QImage::Format_ARGB32
                            || image.format() == QImage::Format_ARGB32_Premultiplied)
        ? image
        : image.convertToFormat(QImage::Format_ARGB32);

    const int w = argb.width();
    const int h = argb.height();
    std::vector<uint8_t> mask(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    for (int y = 0; y < h; ++y) {
        const auto* scan = reinterpret_cast<const uint32_t*>(argb.constScanLine(y));
        for (int x = 0; x < w; ++x) {
            mask[static_cast<size_t>(y * w + x)] = static_cast<uint8_t>(qAlpha(scan[x]));
        }
    }
    return classifyAlphaMask(mask.data(), w, h, hotspotX, hotspotY);
}

CursorClassifier::Classification CursorClassifier::classifyAlphaGrid(
    const QStringList& alphaGrid,
    int hotspotX,
    int hotspotY)
{
    if (alphaGrid.isEmpty()) {
        return {CursorClass::Unknown, 0.0};
    }
    const int h = static_cast<int>(alphaGrid.size());
    const int w = static_cast<int>(alphaGrid.first().size());
    if (w <= 0 || h <= 0) {
        return {CursorClass::Unknown, 0.0};
    }

    std::vector<uint8_t> mask(static_cast<size_t>(w) * static_cast<size_t>(h), 0);
    for (int y = 0; y < h; ++y) {
        const QString& row = alphaGrid.at(y);
        const int cols = std::min(w, static_cast<int>(row.size()));
        for (int x = 0; x < cols; ++x) {
            mask[static_cast<size_t>(y * w + x)] = (row.at(x) == QLatin1Char('#')) ? 255 : 0;
        }
    }
    return classifyAlphaMask(mask.data(), w, h, hotspotX, hotspotY);
}

double CursorClassifier::magneticGain(CursorClass cursorClass, double moveDeltaPx) noexcept
{
    if (moveDeltaPx < 4.0
        && (cursorClass == CursorClass::ResizeH
            || cursorClass == CursorClass::ResizeV
            || cursorClass == CursorClass::Hand)) {
        return 0.5;
    }
    return 1.0;
}

QString CursorClassifier::className(CursorClass cursorClass)
{
    switch (cursorClass) {
    case CursorClass::IBeam:
        return QStringLiteral("IBeam");
    case CursorClass::ResizeH:
        return QStringLiteral("ResizeH");
    case CursorClass::ResizeV:
        return QStringLiteral("ResizeV");
    case CursorClass::Hand:
        return QStringLiteral("Hand");
    case CursorClass::Arrow:
        return QStringLiteral("Arrow");
    case CursorClass::Unknown:
        return QStringLiteral("Unknown");
    }
    return QStringLiteral("Unknown");
}

CursorClassifier::CursorClass CursorClassifier::parseClassName(const QString& name) noexcept
{
    if (name == QLatin1String("IBeam")) {
        return CursorClass::IBeam;
    }
    if (name == QLatin1String("ResizeH")) {
        return CursorClass::ResizeH;
    }
    if (name == QLatin1String("ResizeV")) {
        return CursorClass::ResizeV;
    }
    if (name == QLatin1String("Hand")) {
        return CursorClass::Hand;
    }
    if (name == QLatin1String("Arrow")) {
        return CursorClass::Arrow;
    }
    return CursorClass::Unknown;
}

} // namespace duoguac
