#include "ImageCodecRegistry.h"
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonArray>
#include <QImageWriter>
#include <QUuid>
#include <QMutex>
#ifdef CT_EXTENDED_IO
#include <itkNiftiImageIO.h>
#include <itkMetaImageIO.h>
#include <gdcmImageWriter.h>
#include <gdcmImage.h>
#include <gdcmUIDGenerator.h>
#include <tiffio.h>
#endif

namespace ct::io {
using T = RawPixelType;
QStringList ImageCodecRegistry::extensions() {
    QStringList result = {"raw", "bin", "vol", "img", "png", "bmp", "jpg", "jpeg", "pgm"};
    if (QImageWriter::supportedImageFormats().contains("webp"))
        result << "webp";
#ifdef CT_EXTENDED_IO
    result << "tif" << "tiff" << "dcm" << "ima" << "dicom" << "mha" << "mhd" << "nii" << "nii.gz";
#else
    result << "tif" << "tiff";
#endif
    return result;
}
bool ImageCodecRegistry::supports(QString e, T t) {
    if (!extensions().contains(e) || unsigned(t) > 8)
        return false;
    if (QStringList{"raw", "bin", "vol", "img"}.contains(e))
        return true;
    if (e == "png")
        return t == T::UInt8 || t == T::UInt16;
#ifdef CT_EXTENDED_IO
    if (e == "tif" || e == "tiff" || e == "mha" || e == "mhd" || e == "nii" || e == "nii.gz")
        return pixelInfo(t).bytes != 3;
    if (e == "dcm" || e == "dicom" || e == "ima")
        return t == T::UInt8 || t == T::UInt16 || t == T::Int16;
#else
    if (e == "tif" || e == "tiff")
        return t == T::UInt8 || t == T::UInt16;
#endif
    return t == T::UInt8;
}
QString ImageCodecRegistry::uid() {
#ifdef CT_EXTENDED_IO
    static QMutex mutex;
    QMutexLocker guard(&mutex);
    gdcm::UIDGenerator gen;
    return QString::fromLatin1(gen.Generate());
#else
    return {};
#endif
}
#ifdef CT_EXTENDED_IO
using TiffPtr = std::unique_ptr<TIFF, decltype(&TIFFClose)>;
static TiffPtr tiff(const QString &path, const char *mode) {
#ifdef _WIN32
    return TiffPtr(TIFFOpenW(path.toStdWString().c_str(), mode), TIFFClose);
#else
    return TiffPtr(TIFFOpen(path.toUtf8().constData(), mode), TIFFClose);
#endif
}
bool ImageCodecRegistry::readTiff(const QString &path, LoadedCtImage *out, int slice) {
    auto file = tiff(path, "r");
    auto *f = file.get();
    if (!f)
        return false;
    const int count = int(TIFFNumberOfDirectories(f));
    if (!count || !TIFFSetDirectory(f, slice < 0 ? 0 : slice))
        return false;
    uint32_t w = 0, h = 0;
    uint16_t bits = 0, fmt = 1, samples = 1, photo = 1, orient = 1, compression = 1;
    TIFFGetField(f, TIFFTAG_IMAGEWIDTH, &w);
    TIFFGetField(f, TIFFTAG_IMAGELENGTH, &h);
    TIFFGetFieldDefaulted(f, TIFFTAG_BITSPERSAMPLE, &bits);
    TIFFGetFieldDefaulted(f, TIFFTAG_SAMPLEFORMAT, &fmt);
    TIFFGetFieldDefaulted(f, TIFFTAG_SAMPLESPERPIXEL, &samples);
    TIFFGetField(f, TIFFTAG_PHOTOMETRIC, &photo);
    TIFFGetFieldDefaulted(f, TIFFTAG_ORIENTATION, &orient);
    TIFFGetFieldDefaulted(f, TIFFTAG_COMPRESSION, &compression);
    if (!w || !h || quint64(w) * h > 268435456 || samples != 1 || photo != 1 || orient != 1 ||
        TIFFIsTiled(f) || (bits != 8 && bits != 16 && bits != 32) || fmt > 3 || !fmt ||
        (fmt == 3 && bits != 32))
        return false;
    // Retain the existing metadata-aware loader for baseline CTStudio exports.
    if (count == 1 && fmt == 1 && bits <= 16 && compression == 1)
        return false;
    const qsizetype stride = w * (bits / 8);
    if (TIFFScanlineSize(f) != stride)
        return false;
    QByteArray buf(stride * h, Qt::Uninitialized);
    for (uint32_t y = 0; y < h; ++y)
        if (TIFFReadScanline(f, buf.data() + y * stride, y) < 0)
            return false;
    const T type = fmt == 3     ? T::Float32
                   : fmt == 2   ? (bits == 8    ? T::Int8
                                   : bits == 16 ? T::Int16
                                                : T::Int32)
                   : bits == 8  ? T::UInt8
                   : bits == 16 ? T::UInt16
                                : T::UInt32;
    char *desc = nullptr;
    QJsonObject metadata;
    if (TIFFGetField(f, TIFFTAG_IMAGEDESCRIPTION, &desc) && desc)
        metadata = QJsonDocument::fromJson(desc).object();
    out->native = unpack(reinterpret_cast<const uchar *>(buf.constData()), w, h, type, false,
                         metadata["validBits"].toInt(bits));
    if (!out->native)
        return false;
    auto plane = std::make_shared<ImageDataDescriptor>(*out->native);
    plane->slope = metadata["slope"].toDouble(1);
    plane->intercept = metadata["intercept"].toDouble();
    auto origin = metadata["origin"].toArray(), axes = metadata["axes"].toArray(),
         spacing = metadata["spacing"].toArray();
    if (axes.size() == 9 && origin.size() == 3 && spacing.size() == 3) {
        for (int i = 0; i < 3; ++i) {
            plane->spacing[i] = spacing[i].toDouble();
            plane->origin[i] = origin[i].toDouble();
        }
        for (int i = 0; i < 9; ++i)
            plane->axes[i] = axes[i].toDouble();
        plane->positioned = metadata["positioned"].toBool();
    }
    out->native = plane;
    out->image = out->native->display();
    out->validBits = out->native->bits;
    out->formatDescription = QString("TIFF ") + pixelInfo(type).name;
    out->sliceCount = count;
    out->sliceIndex = qMax(slice, 0);
    out->metadata = metadata;
    out->pixelSpacingMm = metadata["pixelSpacingMm"].toDouble();
    return !out->image.isNull();
}
static bool writeTiff(const QString &path, const EncodedImage &a) {
    auto file = tiff(path, a.bytes.size() > 4000000000LL ? "w8" : "w");
    auto *f = file.get();
    if (!f)
        return false;
    const auto &g = a.geometry;
    const auto info = pixelInfo(g.type);
    const qsizetype stride = g.width * info.bytes;
    for (int z = 0; z < a.depth; ++z) {
        TIFFSetField(f, TIFFTAG_IMAGEWIDTH, g.width);
        TIFFSetField(f, TIFFTAG_IMAGELENGTH, g.height);
        TIFFSetField(f, TIFFTAG_SAMPLESPERPIXEL, 1);
        TIFFSetField(f, TIFFTAG_BITSPERSAMPLE, info.bytes * 8);
        TIFFSetField(f, TIFFTAG_SAMPLEFORMAT, g.type == T::Float32 ? 3 : info.negative ? 2 : 1);
        TIFFSetField(f, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
        TIFFSetField(f, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(f, TIFFTAG_COMPRESSION, COMPRESSION_ADOBE_DEFLATE);
        TIFFSetField(f, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(f, 0));
        auto slice = g;
        slice.shift(0, 0, z);
        QJsonArray origin, spacing, axes;
        for (double v : slice.origin)
            origin.append(v);
        for (double v : g.spacing)
            spacing.append(v);
        for (double v : g.axes)
            axes.append(v);
        const auto json = QJsonDocument(QJsonObject{{"origin", origin},
                                                    {"spacing", spacing},
                                                    {"axes", axes},
                                                    {"positioned", g.positioned},
                                                    {"validBits", g.bits},
                                                    {"pixelSpacingMm", g.spacing[0]},
                                                    {"slope", g.slope},
                                                    {"intercept", g.intercept}})
                              .toJson(QJsonDocument::Compact);
        TIFFSetField(f, TIFFTAG_IMAGEDESCRIPTION, json.constData());
        for (int y = 0; y < g.height; ++y)
            if (TIFFWriteScanline(
                    f, const_cast<char *>(a.bytes.constData()) + (qsizetype(z) * g.height + y) * stride, y) <
                0)
                return false;
        if (!TIFFWriteDirectory(f))
            return false;
    }
    return TIFFFlush(f) != 0;
}
static bool writeVolume(const QString &path, const EncodedImage &a, bool nii) {
    const auto &g = a.geometry;
    itk::ImageIOBase::Pointer io;
    if (nii)
        io = itk::NiftiImageIO::New();
    else
        io = itk::MetaImageIO::New();
    using C = itk::IOComponentEnum;
    const C types[] = {C::UCHAR, C::USHORT, C::SHORT, C::FLOAT, C::CHAR, C::UINT, C::INT, C::UINT, C::INT};
    io->SetFileName(path.toStdString());
    io->SetNumberOfDimensions(3);
    io->SetPixelType(itk::IOPixelEnum::SCALAR);
    io->SetComponentType(types[int(g.type)]);
    io->SetNumberOfComponents(1);
    itk::ImageIORegion region(3);
    for (int i = 0; i < 3; ++i) {
        const int n = i == 0 ? g.width : i == 1 ? g.height : a.depth;
        region.SetSize(i, n);
        io->SetDimensions(i, n);
        if (!(g.spacing[i] > 0))
            return false;
        io->SetSpacing(i, g.spacing[i]);
        io->SetOrigin(i, g.origin[i]);
        io->SetDirection(i, std::vector<double>(g.axes.begin() + 3 * i, g.axes.begin() + 3 * i + 3));
    }
    io->SetIORegion(region);
    io->Write(a.bytes.constData());
    return true;
}
static bool writeDicom(const QString &path, const EncodedImage &a) {
    const auto &g = a.geometry;
    if (a.depth != 1 || g.width > 65535 || g.height > 65535 || a.bytes.size() > 0xfffffffeLL ||
        !(g.spacing[0] > 0 && g.spacing[1] > 0) || !g.positioned)
        return false;
    gdcm::ImageWriter writer;
    writer.SetFileName(path.toStdString().c_str());
    auto &im = writer.GetImage();
    im.SetNumberOfDimensions(2);
    im.SetDimension(0, g.width);
    im.SetDimension(1, g.height);
    im.SetSpacing(g.spacing.data());
    im.SetOrigin(g.origin.data());
    im.SetDirectionCosines(g.axes.data());
    im.SetSlope(g.slope);
    im.SetIntercept(g.intercept);
    gdcm::PixelFormat pf(g.type == T::UInt8   ? gdcm::PixelFormat::UINT8
                         : g.type == T::Int16 ? gdcm::PixelFormat::INT16
                                              : gdcm::PixelFormat::UINT16);
    pf.SetBitsStored(g.bits);
    pf.SetHighBit(g.bits - 1);
    im.SetPixelFormat(pf);
    im.SetPhotometricInterpretation(gdcm::PhotometricInterpretation::MONOCHROME2);
    im.SetTransferSyntax(gdcm::TransferSyntax::ExplicitVRLittleEndian);
    gdcm::DataElement pixels(gdcm::Tag(0x7fe0, 0x10));
    pixels.SetByteValue(a.bytes.constData(), uint32_t(a.bytes.size()));
    im.SetDataElement(pixels);
    auto &ds = writer.GetFile().GetDataSet();
    auto set = [&](uint16_t group, uint16_t el, QString text, gdcm::VR::VRType vr) {
        auto bytes = text.toLatin1();
        if (bytes.size() % 2)
            bytes.append(vr == gdcm::VR::UI ? '\0' : ' ');
        gdcm::DataElement de(gdcm::Tag(group, el));
        de.SetVR(vr);
        de.SetByteValue(bytes.constData(), uint32_t(bytes.size()));
        ds.Replace(de);
    };
    set(8, 8, "DERIVED\\SECONDARY", gdcm::VR::CS);
    set(8, 0x60, "OT", gdcm::VR::CS);
    set(8, 0x18, ImageCodecRegistry::uid(), gdcm::VR::UI);
    set(0x20, 0xd, a.studyUid, gdcm::VR::UI);
    set(0x20, 0xe, a.seriesUid, gdcm::VR::UI);
    set(0x20, 0x13, QString::number(a.instance), gdcm::VR::IS);
    auto dsString = [](const double *v, int n) {
        QStringList items;
        for (int i = 0; i < n; ++i)
            items << QString::number(v[i], 'g', 10);
        return items.join('\\');
    };
    set(0x20, 0x32, dsString(g.origin.data(), 3), gdcm::VR::DS);
    set(0x20, 0x37, dsString(g.axes.data(), 6), gdcm::VR::DS);
    set(0x28, 0x30, QString::number(g.spacing[1]) + "\\" + QString::number(g.spacing[0]), gdcm::VR::DS);
    return writer.Write();
}
#else
bool ImageCodecRegistry::readTiff(const QString &, LoadedCtImage *, int) {
    return false;
}
#endif

bool ImageCodecRegistry::write(const QString &path, const EncodedImage &a, QString &error) {
    const auto &g = a.geometry;
    const QString e =
        path.endsWith(".nii.gz", Qt::CaseInsensitive) ? "nii.gz" : QFileInfo(path).suffix().toLower();
    error = QString("Unsupported or invalid output: %1").arg(e);
    if (!supports(e, g.type) || g.width <= 0 || g.height <= 0 || a.depth < 1)
        return false;
    const auto b = pixelInfo(g.type).bytes;
    const qsizetype size = qsizetype(g.width) * g.height;
    if (size > a.bytes.size() / a.depth / b || size * a.depth * b != a.bytes.size())
        return false;
    try {
        if (isRawBinaryPath(path) || e == "img" || e == "vol") {
            QByteArray data = a.bytes;
            if (a.bigEndian && b > 1) {
                auto *p = data.data();
                for (qsizetype i = 0; i < data.size(); i += b)
                    std::reverse(p + i, p + i + b);
            }
            QFile f(path);
            return f.open(QIODevice::WriteOnly | QIODevice::NewOnly) && f.write(data) == data.size() &&
                   f.flush();
        }
#ifdef CT_EXTENDED_IO
        if (e == "tiff" || e == "tif")
            return writeTiff(path, a);
        if (e == "mha" || e == "mhd" || e.startsWith("nii")) {
            error = "Volume output requires positive X/Y/Z spacing";
            return writeVolume(path, a, e.startsWith("nii"));
        }
        if (e == "dcm" || e == "ima" || e == "dicom") {
            error = "DICOM requires known orientation, position and spacing";
            return writeDicom(path, a);
        }
#endif
        if (a.depth != 1)
            return false;
        QImage image(g.width, g.height, b == 1 ? QImage::Format_Grayscale8 : QImage::Format_Grayscale16);
        if (image.isNull())
            return false;
        for (int y = 0; y < g.height; ++y)
            memcpy(image.scanLine(y), a.bytes.constData() + qsizetype(y) * g.width * b, g.width * b);
        if (e == "tiff" || e == "tif")
            return saveLosslessTiffFile(path, image, {}, &error);
        QImageWriter writer(path);
        if (e == "jpg" || e == "jpeg")
            writer.setQuality(a.quality);
        if (e == "webp")
            writer.setQuality(100);
        if (writer.write(image))
            return true;
        error = writer.errorString();
    } catch (const std::exception &ex) {
        error = QString::fromUtf8(ex.what());
    }
    return false;
}
} // namespace ct::io
