#include "photocorners.h"

#include <QPainter>
#include <QPainterPath>

QImage photocorners::strip(int columns, qreal tileSize, qreal gap, qreal radius, qreal dpr, const QColor &color) {
    // The bounds only keep a malformed id from asking for a huge image.
    if (columns < 1 || columns > 1000 || !(tileSize > 0 && tileSize <= 4096) || !(gap >= 0 && gap <= 64)
        || !(radius > 0 && radius <= 32) || !(dpr > 0 && dpr <= 8) || !color.isValid())
        return {};
    const qreal width = columns * (tileSize + gap) - gap;
    const QSize pixels(qCeil(width * dpr), qCeil(radius * dpr));
    if (pixels.width() > 32768)
        return {};
    QImage image(pixels, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.scale(pixels.width() / width, pixels.height() / radius);
    QPainterPath outside; // odd-even: a tile's square less its rounded one
    for (int i = 0; i < columns; ++i) {
        const QRectF tile(i * (tileSize + gap), 0, tileSize, tileSize);
        outside.addRect(tile);
        outside.addRoundedRect(tile, radius, radius);
    }
    painter.fillPath(outside, color);
    return image;
}

QImage PhotoCornersProvider::requestImage(const QString &id, QSize *size, const QSize &) {
    const QStringList parts = id.split(QLatin1Char('/'));
    QImage image;
    if (parts.size() == 6)
        image = photocorners::strip(parts[0].toInt(), parts[1].toDouble(), parts[2].toDouble(), parts[3].toDouble(),
                                    parts[4].toDouble(), QColor(QLatin1Char('#') + parts[5]));
    if (size)
        *size = image.size();
    return image;
}
