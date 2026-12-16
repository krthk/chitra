// Minimal EXIF reader for the info panel (F1.4): camera and exposure tags from a JPEG's
// APP1 segment, and the capture time for files added to iCloud (F3.7). Apple keeps these in the thumbnail and display JPEG derivatives, so the
// panel reads the cached thumbnail instead of downloading the original.
// Not thread-affine; call it off the GUI thread (it reads the file).

#pragma once

#include <QByteArray>
#include <QString>

namespace chitra {

struct ExifInfo {
    QString make;
    QString model;
    QString lensModel;
    double fNumber = 0;      // 1.78
    double exposureTime = 0; // seconds
    double exposureBias = 0; // EV
    bool hasExposureBias = false;
    double focalLength = 0;  // mm, physical
    int focalLength35mm = 0; // mm, 35 mm equivalent
    int iso = 0;
    QString dateTimeOriginal;   // "2025:09:12 14:30:05", the camera's local time
    QString offsetTimeOriginal; // "+02:00"; empty when the camera didn't record it

    bool hasCamera() const { return !make.isEmpty() || !model.isEmpty(); }
    bool hasExposure() const { return fNumber > 0 || exposureTime > 0 || iso > 0 || focalLength > 0; }
    bool isEmpty() const { return !hasCamera() && !hasExposure() && lensModel.isEmpty(); }

    // "Apple iPhone 16 Pro"; the model alone when it already names the maker.
    QString cameraName() const;
    // The lens model without the camera's name in front ("Back triple camera 6.765mm f/1.78").
    QString lensName() const;
    // Display strings; empty when the tag is missing. Units are the same in every UI language.
    QString apertureText() const;     // "ƒ1.78"
    QString shutterText() const;      // "1/120 s", "2 s"
    QString isoText() const;          // "ISO 80"
    QString focalText() const;        // "24 mm" (35 mm equivalent when known)
    QString exposureBiasText() const; // "0 ev", "−0.3 ev"
};

class ExifReader {
public:
    // Parses EXIF from JPEG bytes (the start of the file is enough; APP1 comes first).
    static ExifInfo parseJpeg(const QByteArray &data);
    // Reads the first bytes of a JPEG file and parses them. Empty result for non-JPEG files,
    // missing files or files without EXIF.
    static ExifInfo readFile(const QString &path);
};

} // namespace chitra
