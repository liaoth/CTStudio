#include "ImageCodecRegistry.h"
#include "Logging.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QImageReader>
#include <QImageWriter>
#include <QUuid>
#include <QMutex>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#ifdef CT_EXTENDED_IO
#include <itkNiftiImageIO.h>
#include <itkMetaImageIO.h>
#include <gdcmImageReader.h>
#include <gdcmImageWriter.h>
#include <gdcmImage.h>
#include <gdcmUIDGenerator.h>
#include <gdcmStringFilter.h>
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
struct MemTiffStream {
    const char *data = nullptr;
    toff_t size = 0;
    toff_t pos = 0;
};
static tmsize_t memTiffRead(thandle_t h, void *buf, tmsize_t n) {
    auto *s = static_cast<MemTiffStream *>(h);
    if (!s || n <= 0 || s->pos >= s->size) return 0;
    const toff_t avail = s->size - s->pos;
    const tmsize_t take = static_cast<tmsize_t>(std::min<toff_t>(static_cast<toff_t>(n), avail));
    std::memcpy(buf, s->data + s->pos, static_cast<std::size_t>(take));
    s->pos += static_cast<toff_t>(take);
    return take;
}
static tmsize_t memTiffWrite(thandle_t, void *, tmsize_t) { return 0; }
static toff_t memTiffSeek(thandle_t h, toff_t off, int whence) {
    auto *s = static_cast<MemTiffStream *>(h);
    if (!s) return static_cast<toff_t>(-1);
    int64_t next = 0;
    if (whence == SEEK_SET) next = static_cast<int64_t>(off);
    else if (whence == SEEK_CUR) next = static_cast<int64_t>(s->pos) + static_cast<int64_t>(off);
    else if (whence == SEEK_END) next = static_cast<int64_t>(s->size) + static_cast<int64_t>(off);
    else return static_cast<toff_t>(-1);
    if (next < 0) return static_cast<toff_t>(-1);
    s->pos = static_cast<toff_t>(next);
    return s->pos;
}
static int memTiffClose(thandle_t) { return 0; }
static toff_t memTiffSize(thandle_t h) {
    auto *s = static_cast<MemTiffStream *>(h);
    return s ? s->size : 0;
}
static int memTiffMap(thandle_t, void **, toff_t *) { return 0; }
static void memTiffUnmap(thandle_t, void *, toff_t) {}

bool ImageCodecRegistry::readTiff(const QString &path,
                                  LoadedCtImage *out,
                                  int slice,
                                  const ImageDecodeOptions &options,
                                  bool *outRoiApplied) {
    if (outRoiApplied) *outRoiApplied = false;
    const QRect *partialRoi = options.roi.isValid() ? &options.roi : nullptr;
    const bool skipDisplay = !options.buildDisplayImage;
    const bool computeStats = options.needsStats();
    const QByteArray *prefetchedBytes = options.prefetchedBytes;
    MemTiffStream memStream;
    TiffPtr file(nullptr, TIFFClose);
    if (prefetchedBytes && !prefetchedBytes->isEmpty()) {
        memStream.data = prefetchedBytes->constData();
        memStream.size = static_cast<toff_t>(prefetchedBytes->size());
        memStream.pos = 0;
        file.reset(TIFFClientOpen("memory.tif", "rm", &memStream,
                                  memTiffRead, memTiffWrite, memTiffSeek,
                                  memTiffClose, memTiffSize, memTiffMap, memTiffUnmap));
    } else {
        file = tiff(path, "rm");
    }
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
    char *desc = nullptr;
    QJsonObject metadata;
    if (TIFFGetField(f, TIFFTAG_IMAGEDESCRIPTION, &desc) && desc)
        metadata = QJsonDocument::fromJson(desc).object();
    // Retain the existing metadata-aware loader for baseline CTStudio single-image exports and
    // third-party uncompressed TIFFs that do not carry ImageCodecRegistry spatial JSON (unless
    // caller explicitly requests batch partial-ROI decoding).
    const bool hasSpatialJson =
        metadata.contains(QStringLiteral("axes")) && metadata.contains(QStringLiteral("origin")) &&
        metadata.contains(QStringLiteral("spacing"));
    const bool applyPartialRoi =
        partialRoi && partialRoi->isValid() &&
        QRect(0, 0, int(w), int(h)).contains(*partialRoi) &&
        !(partialRoi->x() == 0 && partialRoi->y() == 0 &&
          partialRoi->width() == int(w) && partialRoi->height() == int(h));
    if (count == 1 && fmt == 1 && bits <= 16 && compression == 1 && !hasSpatialJson && !applyPartialRoi)
        return false;
    const int elemBytes = bits / 8;
    const qsizetype stride = qsizetype(w) * elemBytes;
    if (TIFFScanlineSize(f) != stride)
        return false;

    const int outW = applyPartialRoi ? partialRoi->width() : int(w);
    const int outH = applyPartialRoi ? partialRoi->height() : int(h);
    const qsizetype outRowBytes = qsizetype(outW) * elemBytes;
    QByteArray buf(outRowBytes * outH, Qt::Uninitialized);
    if (applyPartialRoi) {
        QByteArray rowBuf(stride, Qt::Uninitialized);
        const uint32_t yStart = static_cast<uint32_t>(partialRoi->y());
        const uint32_t yEnd = yStart + static_cast<uint32_t>(partialRoi->height());
        const qsizetype xOff = qsizetype(partialRoi->x()) * elemBytes;
        uint32_t rowsPerStrip = 1;
        TIFFGetFieldDefaulted(f, TIFFTAG_ROWSPERSTRIP, &rowsPerStrip);
        if (rowsPerStrip == 0) rowsPerStrip = h;
        // For compressed strips (LZW/Deflate/PackBits/ZSTD), libtiff cannot seek mid-strip:
        // decode from the start of the strip containing yStart (still skips earlier & later strips).
        const uint32_t readStart =
            (compression != COMPRESSION_NONE && rowsPerStrip > 1)
                ? (yStart / rowsPerStrip) * rowsPerStrip
                : yStart;
        for (uint32_t y = readStart; y < yEnd; ++y) {
            if (TIFFReadScanline(f, rowBuf.data(), y) < 0)
                return false;
            if (y >= yStart) {
                std::memcpy(buf.data() + qsizetype(y - yStart) * outRowBytes,
                            rowBuf.constData() + xOff,
                            static_cast<std::size_t>(outRowBytes));
            }
        }
    } else if (compression == COMPRESSION_NONE && TIFFNumberOfStrips(f) == 1 &&
               TIFFStripSize(f) == static_cast<tmsize_t>(buf.size())) {
        if (TIFFReadEncodedStrip(f, 0, buf.data(), static_cast<tmsize_t>(buf.size())) !=
            static_cast<tmsize_t>(buf.size()))
            return false;
    } else {
        for (uint32_t y = 0; y < h; ++y)
            if (TIFFReadScanline(f, buf.data() + qsizetype(y) * stride, y) < 0)
                return false;
    }
    const T type = fmt == 3     ? T::Float32
                   : fmt == 2   ? (bits == 8    ? T::Int8
                                   : bits == 16 ? T::Int16
                                                : T::Int32)
                   : bits == 8  ? T::UInt8
                   : bits == 16 ? T::UInt16
                                : T::UInt32;
    out->native = unpack(reinterpret_cast<const uchar *>(buf.constData()), outW, outH, type, false,
                         metadata["validBits"].toInt(bits), computeStats);
    if (!out->native)
        return false;
    auto plane = std::make_shared<ImageDataDescriptor>(*out->native);
    plane->slope = metadata["slope"].toDouble(1);
    plane->intercept = metadata["intercept"].toDouble();
    auto origin = metadata["origin"].toArray(), axes = metadata["axes"].toArray(),
         spacing = metadata["spacing"].toArray();
    double spacingMm = metadata["pixelSpacingMm"].toDouble(0.0);
    if (!(spacingMm > 0.0)) {
        float xRes = 0.0f;
        uint16_t resUnit = RESUNIT_NONE;
        if (TIFFGetField(f, TIFFTAG_XRESOLUTION, &xRes) && xRes > 0.0f) {
            TIFFGetFieldDefaulted(f, TIFFTAG_RESOLUTIONUNIT, &resUnit);
            if (resUnit == RESUNIT_CENTIMETER)
                spacingMm = 10.0 / double(xRes);
            else if (resUnit == RESUNIT_INCH)
                spacingMm = 25.4 / double(xRes);
        }
    }
    if (axes.size() == 9 && origin.size() == 3 && spacing.size() == 3) {
        for (int i = 0; i < 3; ++i) {
            plane->spacing[i] = spacing[i].toDouble();
            plane->origin[i] = origin[i].toDouble();
        }
        for (int i = 0; i < 9; ++i)
            plane->axes[i] = axes[i].toDouble();
        plane->positioned = metadata["positioned"].toBool();
    } else if (spacingMm > 0.0) {
        plane->spacing[0] = plane->spacing[1] = spacingMm;
    }
    if (applyPartialRoi) {
        plane->shift(partialRoi->x(), partialRoi->y(), 0);
        if (outRoiApplied) *outRoiApplied = true;
    }
    out->native = plane;
    if (!skipDisplay)
        out->image = out->native->display();
    out->validBits = out->native->bits;
    out->formatDescription = QString("TIFF ") + pixelInfo(type).name;
    out->sliceCount = count;
    out->sliceIndex = qMax(slice, 0);
    out->metadata = metadata;
    out->pixelSpacingMm = spacingMm > 0.0 ? spacingMm : plane->spacing[0];
    if (metadata.contains(QStringLiteral("windowWidth")) &&
        metadata.value(QStringLiteral("windowWidth")).toDouble() > 0.0) {
        out->hasWindowPreset = true;
        out->windowCenter = metadata.value(QStringLiteral("windowCenter")).toDouble();
        out->windowWidth = metadata.value(QStringLiteral("windowWidth")).toDouble();
    }
    if (metadata.contains(QStringLiteral("gamma")) || metadata.contains(QStringLiteral("invert"))) {
        out->hasGammaInvert = true;
        out->gamma = std::clamp(metadata.value(QStringLiteral("gamma")).toDouble(1.0), 0.05, 10.0);
        out->invert = metadata.value(QStringLiteral("invert")).toBool(false);
    }
    return skipDisplay ? bool(out->native) : !out->image.isNull();
}
static bool writeTiff(const QString &path, const EncodedImage &a) {
    auto file = tiff(path, a.bytes.size() > 4000000000LL ? "w8" : "w");
    auto *f = file.get();
    if (!f)
        return false;
    const auto &g = a.geometry;
    const auto info = pixelInfo(g.type);
    const qsizetype stride = qsizetype(g.width) * info.bytes;
    for (int z = 0; z < a.depth; ++z) {
        TIFFSetField(f, TIFFTAG_IMAGEWIDTH, g.width);
        TIFFSetField(f, TIFFTAG_IMAGELENGTH, g.height);
        TIFFSetField(f, TIFFTAG_SAMPLESPERPIXEL, 1);
        TIFFSetField(f, TIFFTAG_BITSPERSAMPLE, info.bytes * 8);
        TIFFSetField(f, TIFFTAG_SAMPLEFORMAT, g.type == T::Float32 ? 3 : info.negative ? 2 : 1);
        TIFFSetField(f, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK);
        TIFFSetField(f, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
        TIFFSetField(f, TIFFTAG_COMPRESSION, COMPRESSION_NONE);
        // Large contiguous strips (up to 128 MiB; single strip for standard CT slices) maximize sequential write throughput.
        constexpr qsizetype kMaxStripBytes = 128LL << 20;
        const uint32_t rowsPerStrip = static_cast<uint32_t>(
            std::max<qsizetype>(1, std::min<qsizetype>(g.height, kMaxStripBytes / std::max<qsizetype>(1, stride))));
        TIFFSetField(f, TIFFTAG_ROWSPERSTRIP, rowsPerStrip);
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
        const char *slicePtr = a.bytes.constData() + qsizetype(z) * g.height * stride;
        uint32_t stripIdx = 0;
        for (uint32_t y = 0; y < static_cast<uint32_t>(g.height); y += rowsPerStrip, ++stripIdx) {
            const uint32_t rows = std::min<uint32_t>(rowsPerStrip, static_cast<uint32_t>(g.height) - y);
            const tmsize_t stripBytes = static_cast<tmsize_t>(qsizetype(rows) * stride);
            if (TIFFWriteEncodedStrip(f, stripIdx, const_cast<char *>(slicePtr + qsizetype(y) * stride), stripBytes) !=
                stripBytes)
                return false;
        }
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
    io->SetFileName(QFile::encodeName(path).constData());
    const bool wantGzip = nii && path.endsWith(QStringLiteral(".nii.gz"), Qt::CaseInsensitive);
    io->SetUseCompression(wantGzip);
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
#ifdef _WIN32
    std::ofstream ofs(std::filesystem::path(path.toStdWString()), std::ios::binary | std::ios::trunc);
    if (!ofs.is_open())
        return false;
    gdcm::ImageWriter writer;
    writer.SetStream(ofs);
#else
    gdcm::ImageWriter writer;
    writer.SetFileName(QFile::encodeName(path).constData());
#endif
    auto &im = writer.GetImage();
    im.SetNumberOfDimensions(2);
    im.SetDimension(0, g.width);
    im.SetDimension(1, g.height);
    im.SetSpacing(0, g.spacing[0]);
    im.SetSpacing(1, g.spacing[1]);
    if (g.spacing[2] > 0.0)
        im.SetSpacing(2, g.spacing[2]);
    im.SetOrigin(0, g.origin[0]);
    im.SetOrigin(1, g.origin[1]);
    im.SetOrigin(2, g.origin[2]);
    im.SetDirectionCosines(g.axes.data());
    const double safeSlope = (std::isfinite(g.slope) && g.slope != 0.0) ? g.slope : 1.0;
    const double safeIntercept = std::isfinite(g.intercept) ? g.intercept : 0.0;
    im.SetSlope(safeSlope);
    im.SetIntercept(safeIntercept);
    gdcm::PixelFormat pf(g.type == T::UInt8   ? gdcm::PixelFormat::UINT8
                         : g.type == T::Int16 ? gdcm::PixelFormat::INT16
                                              : gdcm::PixelFormat::UINT16);
    const int maxBits = 8 * pixelInfo(g.type).bytes;
    const int safeBits = std::clamp(g.bits > 0 ? g.bits : maxBits, 1, maxBits);
    pf.SetBitsStored(static_cast<unsigned short>(safeBits));
    pf.SetHighBit(static_cast<unsigned short>(safeBits - 1));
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
    set(8, 0x60, a.modality.isEmpty() ? QStringLiteral("CT") : a.modality, gdcm::VR::CS);
    set(8, 0x18, ImageCodecRegistry::uid(), gdcm::VR::UI);
    set(0x20, 0xd, a.studyUid.isEmpty() ? ImageCodecRegistry::uid() : a.studyUid, gdcm::VR::UI);
    set(0x20, 0xe, a.seriesUid.isEmpty() ? ImageCodecRegistry::uid() : a.seriesUid, gdcm::VR::UI);
    set(0x20, 0x13, QString::number(a.instance), gdcm::VR::IS);
    auto dsString = [](const double *v, int n) {
        QStringList items;
        for (int i = 0; i < n; ++i)
            items << QString::number(v[i], 'g', 10);
        return items.join('\\');
    };
    set(0x20, 0x32, dsString(g.origin.data(), 3), gdcm::VR::DS);
    set(0x20, 0x37, dsString(g.axes.data(), 6), gdcm::VR::DS);
    set(0x28, 0x30, QString::number(g.spacing[1], 'g', 10) + "\\" + QString::number(g.spacing[0], 'g', 10), gdcm::VR::DS);
    if (g.spacing[2] > 0.0)
        set(0x18, 0x88, QString::number(g.spacing[2], 'g', 10), gdcm::VR::DS);
    if (a.hasWindowPreset && std::isfinite(a.windowWidth) && a.windowWidth > 0.0 &&
        std::isfinite(a.windowCenter)) {
        set(0x28, 0x1050, QString::number(a.windowCenter * safeSlope + safeIntercept, 'g', 10), gdcm::VR::DS);
        set(0x28, 0x1051, QString::number(a.windowWidth * std::abs(safeSlope), 'g', 10), gdcm::VR::DS);
    }
    if (!g.unit.isEmpty())
        set(0x28, 0x1054, g.unit, gdcm::VR::LO);
    if (a.deidentify) {
        set(0x10, 0x10, "ANONYMOUS", gdcm::VR::PN);
        set(0x10, 0x20, "DEIDENTIFIED", gdcm::VR::LO);
        set(0x12, 0x62, "YES", gdcm::VR::CS);
        set(0x12, 0x63, "CTStudio Derived Strip", gdcm::VR::LO);
    }
    const bool ok = writer.Write();
#ifdef _WIN32
    ofs.flush();
    ofs.close();
    return ok && !ofs.fail();
#else
    return ok;
#endif
}

bool ImageCodecRegistry::readDicomCompressed(const QString &path, LoadedCtImage *out, int slice, QString *error) {
    if (!out) return false;
    try {
#ifdef _WIN32
        std::ifstream ifs(std::filesystem::path(path.toStdWString()), std::ios::binary);
        if (!ifs.is_open()) {
            if (error) *error = QStringLiteral("无法打开压缩 DICOM 文件");
            return false;
        }
        gdcm::ImageReader reader;
        reader.SetStream(ifs);
#else
        gdcm::ImageReader reader;
        reader.SetFileName(QFile::encodeName(path).constData());
#endif
        if (!reader.Read()) {
            if (error) *error = QStringLiteral("GDCM 无法解码压缩 DICOM 文件");
            return false;
        }
        const gdcm::Image &im = reader.GetImage();
        const unsigned int ndim = im.GetNumberOfDimensions();
        const unsigned int *dims = im.GetDimensions();
        if (ndim < 2 || !dims || dims[0] == 0 || dims[1] == 0) {
            if (error) *error = QStringLiteral("GDCM DICOM 图像尺寸无效");
            return false;
        }
        const int cols = static_cast<int>(dims[0]);
        const int rows = static_cast<int>(dims[1]);
        const int frames = (ndim >= 3 && dims[2] > 0) ? static_cast<int>(dims[2]) : 1;
        if (quint64(cols) * quint64(rows) > 256000000ULL) {
            if (error) *error = QStringLiteral("GDCM DICOM 单帧像素数超出安全上限（256M 像素）");
            return false;
        }
        const gdcm::PixelFormat pf = im.GetPixelFormat();
        if (pf.GetSamplesPerPixel() != 1) {
            if (error) *error = QStringLiteral("当前仅支持单通道灰度 DICOM（SamplesPerPixel=%1）")
                                    .arg(pf.GetSamplesPerPixel());
            return false;
        }
        T type = T::UInt16;
        switch (pf.GetScalarType()) {
        case gdcm::PixelFormat::UINT8:  type = T::UInt8; break;
        case gdcm::PixelFormat::INT8:   type = T::Int8; break;
        case gdcm::PixelFormat::UINT16: type = T::UInt16; break;
        case gdcm::PixelFormat::INT16:  type = T::Int16; break;
        case gdcm::PixelFormat::UINT32: type = T::UInt32; break;
        case gdcm::PixelFormat::INT32:  type = T::Int32; break;
        case gdcm::PixelFormat::FLOAT32: type = T::Float32; break;
        default:
            if (error) *error = QStringLiteral("不支持的压缩 DICOM 像素标量类型");
            return false;
        }
        constexpr quint64 kMaxDecodedBytes = 1024ULL * 1024ULL * 1024ULL; // 1 GiB cap
        const quint64 frameBytes = quint64(cols) * quint64(rows) * quint64(pixelInfo(type).bytes);
        if (frameBytes == 0 || frames <= 0 || quint64(frames) > kMaxDecodedBytes / frameBytes) {
            if (error) *error = QStringLiteral("GDCM 解压像素缓冲区超过 1 GiB 安全上限");
            return false;
        }
        const quint64 expectedTotal = frameBytes * quint64(frames);
        const quint64 bufLen = static_cast<quint64>(im.GetBufferLength());
        if (bufLen < frameBytes || bufLen > kMaxDecodedBytes || bufLen < expectedTotal) {
            if (error) *error = QStringLiteral("GDCM 解压像素缓冲区长度无效或超出上限");
            return false;
        }
        QByteArray decoded(static_cast<qsizetype>(bufLen), Qt::Uninitialized);
        if (!im.GetBuffer(decoded.data())) {
            if (error) *error = QStringLiteral("GDCM 像素解压失败");
            return false;
        }
        const int availFrames = std::max(1, static_cast<int>(bufLen / frameBytes));
        const int totalFrames = std::max(1, std::min(frames, availFrames));
        const int frameIdx = (slice >= 0) ? std::clamp(slice, 0, totalFrames - 1) : (totalFrames / 2);
        const uchar *framePtr = reinterpret_cast<const uchar *>(decoded.constData()) + quint64(frameIdx) * frameBytes;
        auto plane = unpack(framePtr, cols, rows, type, false, pf.GetBitsStored());
        if (!plane) return false;
        auto d = std::make_shared<ImageDataDescriptor>(*plane);
        const double slope = im.GetSlope();
        const double intercept = im.GetIntercept();
        if (std::isfinite(slope) && slope != 0.0 && std::isfinite(intercept)) {
            d->slope = slope;
            d->intercept = intercept;
        }
        const double *sp = im.GetSpacing();
        if (sp) {
            d->spacing[0] = sp[0];
            d->spacing[1] = sp[1];
            d->spacing[2] = ndim >= 3 ? sp[2] : 0.0;
        }
        const double *org = im.GetOrigin();
        const double *cos = im.GetDirectionCosines();
        gdcm::StringFilter sf;
        sf.SetFile(reader.GetFile());
        const QString seriesUid = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0020, 0x000e)).c_str()).trimmed();
        const QString modality = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0008, 0x0060)).c_str()).trimmed();
        const QString rescaleType = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0028, 0x1054)).c_str()).trimmed();
        const QString ipp = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0020, 0x0032)).c_str()).trimmed();
        const QString iop = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0020, 0x0037)).c_str()).trimmed();
        d->series = seriesUid;
        d->unit = !rescaleType.isEmpty() ? rescaleType
                                         : (modality == QStringLiteral("CT") && d->hasCalibration() ? QStringLiteral("HU") : QString());
        if (!ipp.isEmpty() && !iop.isEmpty() && org && cos) {
            for (int i = 0; i < 3; ++i) d->origin[i] = org[i];
            for (int i = 0; i < 6; ++i) d->axes[i] = cos[i];
            for (int i = 0; i < 3; ++i)
                d->axes[i + 6] = d->axes[(i + 1) % 3] * d->axes[3 + (i + 2) % 3] -
                                 d->axes[(i + 2) % 3] * d->axes[3 + (i + 1) % 3];
            d->positioned = true;
        }
        const QString wcStr = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0028, 0x1050)).c_str()).section('\\', 0, 0).trimmed();
        const QString wwStr = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0028, 0x1051)).c_str()).section('\\', 0, 0).trimmed();
        bool okC = false, okW = false;
        const double wc = wcStr.toDouble(&okC);
        const double ww = wwStr.toDouble(&okW);
        if (okC && okW && std::isfinite(wc) && std::isfinite(ww) && ww > 0.0 && d->slope != 0.0) {
            out->windowCenter = (wc - d->intercept) / d->slope;
            out->windowWidth = ww / std::abs(d->slope);
            out->hasWindowPreset = std::isfinite(out->windowCenter) && std::isfinite(out->windowWidth);
        }
        out->native = d;
        out->image = d->display();
        out->validBits = d->bits;
        out->formatDescription = QStringLiteral("DICOM (GDCM) ") + QString::fromLatin1(pixelInfo(type).name);
        out->pixelSpacingMm = d->spacing[0] > 0.0 ? d->spacing[0] : 0.0;
        out->sliceCount = totalFrames;
        out->sliceIndex = frameIdx;
        out->metadata.insert(QStringLiteral("format"), QStringLiteral("DICOM"));
        out->metadata.insert(QStringLiteral("modality"), modality);
        out->metadata.insert(QStringLiteral("rescaleSlope"), d->slope);
        out->metadata.insert(QStringLiteral("rescaleIntercept"), d->intercept);
        return !out->image.isNull();
    } catch (const std::exception &ex) {
        if (error) *error = QString::fromUtf8(ex.what());
        return false;
    }
}

bool ImageCodecRegistry::readCompressedMetaImage(const QString &path, LoadedCtImage *out, int slice, QString *error) {
    if (!out) return false;
    try {
        auto io = itk::MetaImageIO::New();
        io->SetFileName(QFile::encodeName(path).constData());
        io->ReadImageInformation();
        const unsigned int ndim = io->GetNumberOfDimensions();
        if (ndim < 2 || io->GetNumberOfComponents() != 1) {
            if (error) *error = QStringLiteral("MetaImage 仅支持单通道 2D/3D 标量图像");
            return false;
        }
        const int w = static_cast<int>(io->GetDimensions(0));
        const int h = static_cast<int>(io->GetDimensions(1));
        const int depth = ndim >= 3 ? std::max(1, static_cast<int>(io->GetDimensions(2))) : 1;
        if (w <= 0 || h <= 0 || quint64(w) * quint64(h) > 256000000ULL) {
            if (error) *error = QStringLiteral("MetaImage 尺寸超出安全上限");
            return false;
        }
        T type = T::UInt16;
        using C = itk::IOComponentEnum;
        switch (io->GetComponentType()) {
        case C::UCHAR:  type = T::UInt8; break;
        case C::CHAR:   type = T::Int8; break;
        case C::USHORT: type = T::UInt16; break;
        case C::SHORT:  type = T::Int16; break;
        case C::UINT:   type = T::UInt32; break;
        case C::INT:    type = T::Int32; break;
        case C::FLOAT:  type = T::Float32; break;
        default:
            if (error) *error = QStringLiteral("不支持的压缩 MetaImage 像素类型");
            return false;
        }
        const quint64 sliceBytes = quint64(w) * quint64(h) * quint64(pixelInfo(type).bytes);
        const quint64 totalBytes = sliceBytes * quint64(depth);
        if (totalBytes == 0 || totalBytes > 1024ULL * 1024ULL * 1024ULL) {
            if (error) *error = QStringLiteral("压缩 MetaImage 解压后超过 1 GiB 安全上限");
            return false;
        }
        QByteArray buf(static_cast<qsizetype>(totalBytes), Qt::Uninitialized);
        io->Read(buf.data());
        const int sliceIdx = (slice >= 0) ? std::clamp(slice, 0, depth - 1) : (depth / 2);
        auto plane = unpack(reinterpret_cast<const uchar *>(buf.constData()) + quint64(sliceIdx) * sliceBytes,
                            w, h, type, false);
        if (!plane) return false;
        auto d = std::make_shared<ImageDataDescriptor>(*plane);
        for (int i = 0; i < 3; ++i) {
            if (static_cast<unsigned int>(i) < ndim) {
                d->spacing[i] = io->GetSpacing(i);
                d->origin[i] = io->GetOrigin(i);
                const auto dir = io->GetDirection(i);
                for (int r = 0; r < 3 && r < static_cast<int>(dir.size()); ++r) {
                    d->axes[3 * i + r] = dir[static_cast<size_t>(r)];
                }
            }
        }
        d->positioned = true;
        d->shift(0, 0, sliceIdx);
        out->native = d;
        out->image = d->display();
        out->validBits = d->bits;
        out->pixelSpacingMm = d->spacing[0] > 0.0 ? d->spacing[0] : 0.0;
        out->sliceCount = depth;
        out->sliceIndex = sliceIdx;
        out->formatDescription = QStringLiteral("MetaImage (Zlib) %1 (Z %2/%3)")
                                     .arg(QString::fromLatin1(pixelInfo(type).name))
                                     .arg(sliceIdx + 1)
                                     .arg(depth);
        return !out->image.isNull();
    } catch (const std::exception &ex) {
        if (error) *error = QString::fromUtf8(ex.what());
        return false;
    }
}
#else
bool ImageCodecRegistry::readTiff(const QString &, LoadedCtImage *, int, const ImageDecodeOptions &, bool *) {
    return false;
}
bool ImageCodecRegistry::readDicomCompressed(const QString &, LoadedCtImage *, int, QString *error) {
    if (error) *error = QStringLiteral("当前构建未启用 GDCM 扩展 IO，暂不支持压缩 DICOM");
    return false;
}
bool ImageCodecRegistry::readCompressedMetaImage(const QString &, LoadedCtImage *, int, QString *error) {
    if (error) *error = QStringLiteral("当前构建未启用 ITK 扩展 IO，暂不支持压缩 MetaImage");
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
            if (QFileInfo::exists(path)) return false;
            QSaveFile f(path);
            return f.open(QIODevice::WriteOnly) && f.write(data) == data.size() && f.commit();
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
        if (e == "tiff" || e == "tif") {
            SaveLosslessTiffOptions tiffOpts;
            tiffOpts.validBits = g.bits > 0 ? g.bits : b * 8;
            if (g.spacing[0] > 0.0)
                tiffOpts.pixelSpacingMm = g.spacing[0];
            if (a.hasWindowPreset && std::isfinite(a.windowWidth) && a.windowWidth > 0.0 &&
                std::isfinite(a.windowCenter)) {
                tiffOpts.windowCenter = a.windowCenter;
                tiffOpts.windowWidth = a.windowWidth;
            }
            return saveLosslessTiffFile(path, image, tiffOpts, &error);
        }
        QImageWriter writer(path);
        if (e == "jpg" || e == "jpeg") writer.setQuality(a.quality);
        if (e == "webp") writer.setQuality(100);
        if (writer.write(image)) return true;
        error = writer.errorString();
    } catch (const std::exception &ex) {
        error = QString::fromUtf8(ex.what());
    }
    logging::error("io.codec", "Codec write failed (ext={}): {}", e.toStdString(), error.toStdString());
    return false;
}

#ifndef CT_EXTENDED_IO
namespace {
bool verifyClassicTiffHeader(const QString &path,
                             qint64 fileSize,
                             const EncodedImage &expected,
                             QString &error) {
    const auto &g = expected.geometry;
    const auto info = pixelInfo(g.type);
    if (expected.depth != 1) {
        error = QStringLiteral("Multi-page TIFF verification requires extended TIFF codec");
        return false;
    }
    if (fileSize < expected.bytes.size() + 8) {
        error = QStringLiteral("TIFF output smaller than uncompressed pixel payload");
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        error = QStringLiteral("Cannot open written TIFF header");
        return false;
    }
    const QByteArray head = f.read(8);
    if (head.size() < 8) {
        error = QStringLiteral("Truncated TIFF header");
        return false;
    }
    const auto *hb = reinterpret_cast<const uchar *>(head.constData());
    const bool littleEndian = (hb[0] == 'I' && hb[1] == 'I');
    const bool bigEndian = (hb[0] == 'M' && hb[1] == 'M');
    if (!littleEndian && !bigEndian) {
        error = QStringLiteral("Invalid TIFF byte-order magic");
        return false;
    }
    auto u16 = [&](const uchar *p) -> quint16 {
        return littleEndian ? static_cast<quint16>(p[0] | (p[1] << 8))
                            : static_cast<quint16>((p[0] << 8) | p[1]);
    };
    auto u32 = [&](const uchar *p) -> quint32 {
        return littleEndian
                   ? (quint32(p[0]) | (quint32(p[1]) << 8) | (quint32(p[2]) << 16) | (quint32(p[3]) << 24))
                   : ((quint32(p[0]) << 24) | (quint32(p[1]) << 16) | (quint32(p[2]) << 8) | quint32(p[3]));
    };
    if (u16(hb + 2) != 42u) {
        error = QStringLiteral("Unsupported or invalid TIFF version");
        return false;
    }
    const qint64 ifdOffset = static_cast<qint64>(u32(hb + 4));
    if (ifdOffset < 8 || ifdOffset + 2 > fileSize || !f.seek(ifdOffset)) {
        error = QStringLiteral("TIFF IFD offset out of bounds");
        return false;
    }
    const QByteArray countBytes = f.read(2);
    if (countBytes.size() < 2) {
        error = QStringLiteral("Truncated TIFF IFD entry count");
        return false;
    }
    const quint16 numEntries = u16(reinterpret_cast<const uchar *>(countBytes.constData()));
    const qint64 tableBytes = static_cast<qint64>(numEntries) * 12;
    if (numEntries == 0 || ifdOffset + 2 + tableBytes > fileSize) {
        error = QStringLiteral("Invalid or truncated TIFF IFD table");
        return false;
    }
    const QByteArray entries = f.read(tableBytes);
    if (entries.size() < tableBytes) {
        error = QStringLiteral("Failed to read TIFF IFD entries");
        return false;
    }
    quint32 w = 0, h = 0, bps = 0, compression = 1;
    const auto *eb = reinterpret_cast<const uchar *>(entries.constData());
    for (quint16 i = 0; i < numEntries; ++i) {
        const uchar *e = eb + qsizetype(i) * 12;
        const quint16 tag = u16(e);
        const quint16 type = u16(e + 2);
        const quint32 count = u32(e + 4);
        if (count != 1)
            continue;
        const quint32 val = (type == 3) ? quint32(u16(e + 8)) : (type == 4 ? u32(e + 8) : 0u);
        if (tag == 256) w = val;
        else if (tag == 257) h = val;
        else if (tag == 258) bps = val;
        else if (tag == 259) compression = val;
    }
    if (int(w) != g.width || int(h) != g.height || bps != quint32(info.bytes * 8) || compression != 1u) {
        error = QStringLiteral("TIFF header metadata verification failed");
        return false;
    }
    return true;
}
} // namespace
#endif

bool ImageCodecRegistry::verifyHeader(const QString &path, const EncodedImage &expected, QString &error) {
    const QFileInfo fi(path);
    const qint64 fileSize = fi.size();
    if (!fi.isFile() || fileSize <= 0) {
        error = QStringLiteral("Empty or missing result file");
        return false;
    }
    const auto &g = expected.geometry;
    const auto info = pixelInfo(g.type);
    const QString e =
        path.endsWith(QStringLiteral(".nii.gz"), Qt::CaseInsensitive) ? QStringLiteral("nii.gz") : fi.suffix().toLower();
    try {
        if (isRawBinaryPath(path) || e == QStringLiteral("img") || e == QStringLiteral("vol")) {
            if (fileSize != expected.bytes.size()) {
                error = QStringLiteral("RAW output byte size mismatch");
                return false;
            }
            return true;
        }
#ifdef CT_EXTENDED_IO
        if (e == QStringLiteral("tif") || e == QStringLiteral("tiff")) {
            if (fileSize < expected.bytes.size()) {
                error = QStringLiteral("TIFF output smaller than uncompressed pixel payload");
                return false;
            }
            auto file = tiff(path, "rm");
            auto *f = file.get();
            if (!f) {
                error = QStringLiteral("Cannot open written TIFF header");
                return false;
            }
            if (int(TIFFNumberOfDirectories(f)) != expected.depth) {
                error = QStringLiteral("TIFF directory count mismatch");
                return false;
            }
            uint32_t w = 0, h = 0;
            uint16_t bits = 0, fmt = 1, compression = 0;
            TIFFGetField(f, TIFFTAG_IMAGEWIDTH, &w);
            TIFFGetField(f, TIFFTAG_IMAGELENGTH, &h);
            TIFFGetFieldDefaulted(f, TIFFTAG_BITSPERSAMPLE, &bits);
            TIFFGetFieldDefaulted(f, TIFFTAG_SAMPLEFORMAT, &fmt);
            TIFFGetFieldDefaulted(f, TIFFTAG_COMPRESSION, &compression);
            const uint16_t expectedFmt = g.type == T::Float32 ? 3 : info.negative ? 2 : 1;
            if (int(w) != g.width || int(h) != g.height || bits != uint16_t(info.bytes * 8) ||
                fmt != expectedFmt || compression != COMPRESSION_NONE) {
                error = QStringLiteral("TIFF header metadata verification failed");
                return false;
            }
            return true;
        }
        if (e == QStringLiteral("dcm") || e == QStringLiteral("ima") || e == QStringLiteral("dicom")) {
            if (fileSize < expected.bytes.size() + 132) {
                error = QStringLiteral("DICOM output smaller than expected payload");
                return false;
            }
            QFile f(path);
            if (!f.open(QIODevice::ReadOnly)) {
                error = QStringLiteral("Cannot open written DICOM header");
                return false;
            }
            const QByteArray head = f.read(132);
            if (head.size() < 132 || std::memcmp(head.constData() + 128, "DICM", 4) != 0) {
                error = QStringLiteral("Invalid DICOM preamble");
                return false;
            }
#ifdef _WIN32
            std::ifstream ifs(std::filesystem::path(path.toStdWString()), std::ios::binary);
            if (!ifs.is_open()) {
                error = QStringLiteral("Cannot open written DICOM stream for verification");
                return false;
            }
            gdcm::Reader reader;
            reader.SetStream(ifs);
#else
            gdcm::Reader reader;
            reader.SetFileName(QFile::encodeName(path).constData());
#endif
            if (!reader.ReadUpToTag(gdcm::Tag(0x7fe0, 0x0010))) {
                error = QStringLiteral("DICOM header tag verification failed");
                return false;
            }
            gdcm::StringFilter sf;
            sf.SetFile(reader.GetFile());
            const int rows = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0028, 0x0010)).c_str()).trimmed().toInt();
            const int cols = QString::fromLatin1(sf.ToString(gdcm::Tag(0x0028, 0x0011)).c_str()).trimmed().toInt();
            if (rows != g.height || cols != g.width) {
                error = QStringLiteral("DICOM header dimension mismatch");
                return false;
            }
            return true;
        }
        if (e == QStringLiteral("mha") || e == QStringLiteral("mhd")) {
            if (e == QStringLiteral("mha") && fileSize < expected.bytes.size()) {
                error = QStringLiteral("MHA output smaller than uncompressed pixel payload");
                return false;
            }
            auto io = itk::MetaImageIO::New();
            io->SetFileName(QFile::encodeName(path).constData());
            io->ReadImageInformation();
            const int dimX = io->GetNumberOfDimensions() >= 1 ? int(io->GetDimensions(0)) : 0;
            const int dimY = io->GetNumberOfDimensions() >= 2 ? int(io->GetDimensions(1)) : 0;
            const int dimZ = io->GetNumberOfDimensions() >= 3 ? int(io->GetDimensions(2)) : 1;
            if (dimX != g.width || dimY != g.height || dimZ != expected.depth) {
                error = QStringLiteral("MetaImage header dimension mismatch");
                return false;
            }
            if (e == QStringLiteral("mhd")) {
                QFile hdrFile(path);
                if (!hdrFile.open(QIODevice::ReadOnly)) {
                    error = QStringLiteral("Cannot open MHD header to verify companion RAW file");
                    return false;
                }
                QString dataRel;
                while (!hdrFile.atEnd()) {
                    const QByteArray line = hdrFile.readLine();
                    if (line.startsWith("ElementDataFile")) {
                        const int eq = line.indexOf('=');
                        if (eq >= 0)
                            dataRel = QString::fromUtf8(line.mid(eq + 1)).trimmed();
                        break;
                    }
                }
                if (dataRel.isEmpty() || dataRel.compare(QStringLiteral("LOCAL"), Qt::CaseInsensitive) == 0) {
                    if (fileSize < expected.bytes.size()) {
                        error = QStringLiteral("MHD local payload smaller than expected");
                        return false;
                    }
                } else {
                    if (QFileInfo(dataRel).isAbsolute() || dataRel.contains(QStringLiteral("..")) ||
                        dataRel.contains(QLatin1Char(':'))) {
                        error = QStringLiteral("Unsafe MHD ElementDataFile path");
                        return false;
                    }
                    const QFileInfo rawInfo(fi.dir().filePath(dataRel));
                    if (!rawInfo.isFile() || rawInfo.size() < expected.bytes.size()) {
                        error = QStringLiteral("MHD companion RAW file missing or truncated");
                        return false;
                    }
                }
            }
            return true;
        }
        if (e == QStringLiteral("nii") || e == QStringLiteral("nii.gz")) {
            if (e == QStringLiteral("nii") && fileSize < expected.bytes.size() + 348) {
                error = QStringLiteral("NIfTI output smaller than uncompressed pixel payload");
                return false;
            }
            auto io = itk::NiftiImageIO::New();
            io->SetFileName(QFile::encodeName(path).constData());
            io->ReadImageInformation();
            const int dimX = io->GetNumberOfDimensions() >= 1 ? int(io->GetDimensions(0)) : 0;
            const int dimY = io->GetNumberOfDimensions() >= 2 ? int(io->GetDimensions(1)) : 0;
            const int dimZ = io->GetNumberOfDimensions() >= 3 ? int(io->GetDimensions(2)) : 1;
            if (dimX != g.width || dimY != g.height || dimZ != expected.depth) {
                error = QStringLiteral("NIfTI header dimension mismatch");
                return false;
            }
            return true;
        }
#else
        if (e == QStringLiteral("tif") || e == QStringLiteral("tiff")) {
            return verifyClassicTiffHeader(path, fileSize, expected, error);
        }
#endif
        if (e == QStringLiteral("bmp")) {
            if (fileSize < expected.bytes.size()) {
                error = QStringLiteral("Uncompressed image output smaller than pixel payload");
                return false;
            }
        }
        QImageReader reader(path);
        if (!reader.canRead()) {
            error = QStringLiteral("Corrupt or unreadable image header");
            return false;
        }
        const QSize sz = reader.size();
        if (!sz.isValid() || sz.width() != g.width || sz.height() != g.height) {
            error = QStringLiteral("Image header dimension mismatch");
            return false;
        }
        return true;
    } catch (const std::exception &ex) {
        error = QString::fromUtf8(ex.what());
        return false;
    }
}
} // namespace ct::io
