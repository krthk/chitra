#pragma once

#include <QColor>
#include <QImage>
#include <QQuickImageProvider>

// What lies outside the rounded corners of a row of the grid's photos (#790), painted over their
// square ones in the page's color. One strip along the top of a row, and the same one upside down
// along its bottom, round all its photos: Qt Quick can only cut a photo itself to a rounded shape
// with a mask or a shader for each. Every row shares the one texture.
namespace photocorners {
QImage strip(int columns, qreal tileSize, qreal gap, qreal radius, qreal dpr, const QColor &color);
}

// image://corners/<columns>/<tile size>/<gap>/<radius>/<device pixel ratio>/<rrggbb>
class PhotoCornersProvider : public QQuickImageProvider {
public:
    PhotoCornersProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override;
};
