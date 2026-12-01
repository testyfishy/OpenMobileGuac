#pragma once

#include <QImage>
#include <QString>
#include <QStringList>

#include <cstdint>

namespace duoguac {

/**
 * Pure-geometry cursor sprite classifier & magnetic micro-precision gain model
 * matching `protocol-conformance/vectors/cursor_classifier.json`.
 */
class CursorClassifier {
public:
    enum class CursorClass {
        IBeam,
        ResizeH,
        ResizeV,
        Hand,
        Arrow,
        Unknown,
    };

    struct Classification {
        CursorClass cursorClass = CursorClass::Unknown;
        double confidence = 0.0;
    };

    [[nodiscard]] static Classification classifyAlphaMask(
        const uint8_t* alphaMask,
        int width,
        int height,
        int hotspotX,
        int hotspotY);

    [[nodiscard]] static Classification classifyImage(
        const QImage& image,
        int hotspotX,
        int hotspotY);

    [[nodiscard]] static Classification classifyAlphaGrid(
        const QStringList& alphaGrid,
        int hotspotX,
        int hotspotY);

    [[nodiscard]] static double magneticGain(CursorClass cursorClass, double moveDeltaPx) noexcept;
    [[nodiscard]] static QString className(CursorClass cursorClass);
    [[nodiscard]] static CursorClass parseClassName(const QString& name) noexcept;
};

} // namespace duoguac
