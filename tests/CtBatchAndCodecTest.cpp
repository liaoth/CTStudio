#include <barrier>
#include <thread>
#include "io/ImageCodecRegistry.h"
#include "AppSettings.h"
#include "CtModules.h"
#include "i18n/TranslatorLoader.h"
#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageBuffer.h"
#include "imaging/ImageDocument.h"
#include "io/CtImageCodec.h"
#include "io/ImageCodecRegistry.h"
#include "processing/BatchExecutionInternal.h"
#include "processing/BatchProcessing.h"
#include "processing/ImageFilterFramework.h"
#include "processing/ItkAlgorithms.h"
#include "processing/ProcessingPresetStore.h"
#include "ui/components/DirectoryModel.h"
#include "ui/components/FileExplorerPanel.h"
#include "ui/components/ImageCanvas.h"
#include "ui/dialogs/BatchPreviewWidgets.h"
#include "ui/dialogs/BatchStudio.h"
#include "ui/theme/ThemeManager.h"
#include "ui/windows/ImageWindow.h"

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QImageWriter>
#include <QLabel>
#include <QPushButton>
#include <QScopeGuard>
#include <QSpinBox>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QToolButton>
#include <QTreeView>

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

TEST(CtImageProcessing, BrowseLargeDirectory) {
    const QString path = qEnvironmentVariable("CT_BROWSE_TEST");
    if (path.isEmpty())
        return;
    const int count = qEnvironmentVariableIntValue("CT_BROWSE_COUNT");
    ct::FileExplorerPanel panel;
    panel.resize(350, 670);
    panel.show();
    QApplication::processEvents();
    auto *tree = panel.treeView();
    for (int i = 0; i < qMax(1, qEnvironmentVariableIntValue("CT_BROWSE_REPEAT")); ++i) {
        QElapsedTimer clock;
        clock.start();
        panel.setRootDirectory(path);
        auto feedback = clock.elapsed(), last = feedback, worst = feedback;
        qint64 first = -1;
        int n = 0;
        while (clock.elapsed() < 60000) {
            QApplication::processEvents(QEventLoop::AllEvents, 5);
            const auto now = clock.elapsed();
            worst = qMax(worst, now - last);
            last = now;
            n = tree->model()->rowCount(tree->rootIndex());
            if (n > 0 && first < 0)
                first = now;
            if (n >= count)
                break;
            QThread::msleep(1);
        }
        fprintf(stderr, "browse rows=%d feedback=%lld first=%lld total=%lld worst=%lld\n", n, feedback, first,
                clock.elapsed(), worst);
        ASSERT_EQ(n, count);
        if (count == 3001) {
            EXPECT_LT(first, 501);
            EXPECT_LE(clock.elapsed(), 2000);
            EXPECT_LE(worst, 100);
        }
        panel.setRootDirectory({});
        QApplication::processEvents();
    }
}

TEST(CtImageProcessing, NativeRawNineFormatsAndOrders) {
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (int id = 0; id < 9; ++id)
        for (bool be : {false, true}) {
            RawImportOptions o;
            o.width = 4;
            o.height = 1;
            o.bigEndian = be;
            o.pixelType = RawPixelType(id);
            const auto info = pixelInfo(o.pixelType);
            ImageDataDescriptor d;
            d.type = o.pixelType;
            d.bits = info.bytes * 8;
            const bool floating = o.pixelType == RawPixelType::Float32;
            const double values[] = {d.minimum(), floating ? -0.5 : d.maximum() - 1, d.maximum(),
                                     floating ? qQNaN() : 0};
            QByteArray bytes;
            for (auto v : values) {
                auto u = floating ? std::bit_cast<quint32>(float(v)) : quint32(qint64(v));
                for (int k = 0; k < info.bytes; ++k)
                    bytes.append(char(u >> (8 * (be ? info.bytes - k - 1 : k))));
            }
            QFile file(dir.filePath("plane.raw"));
            ASSERT_TRUE(file.open(QIODevice::WriteOnly));
            ASSERT_EQ(file.write(bytes), bytes.size());
            file.close();
            LoadedCtImage a;
            ASSERT_TRUE(loadRawBinaryImage(file.fileName(), o, &a));
            ASSERT_TRUE(a.native);
            EXPECT_EQ(a.native->invalid, int(floating));
            EXPECT_EQ(a.native->low, d.minimum());
            EXPECT_EQ(a.native->high, d.maximum());
            for (int i = 0; i < 3; ++i)
                EXPECT_EQ(a.native->value(i, 0), values[i]);
        }
}

TEST(CtImageProcessing, NativeLosslessFormats) {
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (auto e : ImageCodecRegistry::extensions()) {
        if (e == "jpg" || e == "jpeg" || e == "webp" || e == "bmp" || e == "pgm" || isRawBinaryPath("x." + e))
            continue;
        for (int i = 0; i < 9; ++i) {
            auto t = RawPixelType(i);
            if (!ImageCodecRegistry::supports(e, t))
                continue;
            SCOPED_TRACE((e + "/" + pixelInfo(t).name).toStdString());
            EncodedImage a;
            a.studyUid = ImageCodecRegistry::uid();
            a.seriesUid = ImageCodecRegistry::uid();
            auto &g = a.geometry;
            g.width = 16;
            g.height = 8;
            g.type = t;
            g.bits = pixelInfo(t).bytes * 8;
            g.positioned = true;
            g.spacing = {.25, .5, 1.25};
            g.origin = {5, 3, -2};
            const bool hasExtendedTiff =
                ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32);
            a.depth = (e == "mha" || e == "mhd" || e.startsWith("nii") ||
                       (e.startsWith("tif") && hasExtendedTiff))
                          ? 3
                          : 1;
            for (int k = 0; k < a.depth * 128; ++k) {
                quint32 u = t == RawPixelType::Float32 ? std::bit_cast<quint32>(float(k) * .25f - 64)
                                                       : quint32(k - 90);
                for (int j = 0; j < g.bits / 8; ++j)
                    a.bytes.append(char(u >> (8 * j)));
            }
            const auto path = dir.filePath(QString::number(i) + "." + e);
            QString error;
            if (!ImageCodecRegistry::write(path, a, error)) {
                ADD_FAILURE() << error.toStdString();
                continue;
            }
            LoadedCtImage out;
            if (!loadCtImageFile(path, &out, &error, a.depth - 1) || !out.native) {
                ADD_FAILURE() << error.toStdString();
                continue;
            }
            EXPECT_EQ(out.sliceCount, a.depth);
            EXPECT_EQ(out.native->type, t);
            if (e == "mha" || e == "mhd" || e.startsWith("nii") || e == "dcm" ||
                (e.startsWith("tif") && hasExtendedTiff)) {
                EXPECT_TRUE(out.native->positioned);
                EXPECT_NEAR(out.native->origin[0], 5, 1e-5);
                EXPECT_NEAR(out.native->origin[1], 3, 1e-5);
                EXPECT_NEAR(out.native->origin[2], -2 + 1.25 * (a.depth - 1), 1e-5);
                EXPECT_NEAR(out.native->spacing[0], .25, 1e-5);
                EXPECT_NEAR(out.native->spacing[1], .5, 1e-5);
            }
            auto ref =
                unpack(reinterpret_cast<const uchar *>(a.bytes.constData()), 16, 8 * a.depth, t, false);
            for (int k = 0; k < 128; ++k)
                if (out.native->value(k % 16, k / 16) != ref->value(k % 16, k / 16 + 8 * (a.depth - 1))) {
                    ADD_FAILURE() << "pixel " << k;
                    break;
                }
        }
    }
}

TEST(CtImageProcessing, BatchStudioMapping) {
    using namespace ct::proc;
    QTemporaryDir dir;
    BatchProcessingPlan p;
    p.directory = dir.filePath("results");
    p.raw = {4, 2, ct::io::RawPixelType::UInt32};
    p.roi = {1, 0, 2, 2};
    p.target = 1;
    p.extension = "raw";
    for (int i : {10, 2}) {
        QFile file(dir.filePath(QString::number(i) + ".raw"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        for (int k = 0; k < 8; ++k) {
            quint32 v = k % 4 == 0 ? 0 : 4000000000u + i + k;
            file.write(reinterpret_cast<const char *>(&v), 4);
        }
        p.inputs << file.fileName();
    }
    for (int workers : {1, 4}) {
        p.workers = workers;
        BatchControl c;
        auto report = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(p.toJson()), c);
        ASSERT_TRUE(report.ok()) << report.error.toStdString()
                                 << QJsonDocument(report.entries).toJson().constData();
        ASSERT_EQ(report.written, 2);
        for (int i = 0; i < 2; ++i) {
            auto item = report.entries.at(i).toObject();
            EXPECT_EQ(item["low"].toDouble(), 4000000003.);
            EXPECT_EQ(item["high"].toDouble(), 4000000016.);
            QFile file(report.folder + "/" + item["output"].toString());
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            const auto bytes = file.readAll();
            ASSERT_EQ(bytes.size(), 8);
            for (int j = 0; j < 4; ++j)
                EXPECT_EQ(qFromLittleEndian<quint16>(bytes.constData() + j * 2),
                          std::round((i * 8 + j % 2 + 4 * (j / 2)) / 13. * 65535));
        }
    }
    p.roi = {3, 0, 2, 1};
    BatchControl c;
    auto r = BatchProcessingEngine::run(p, c);
    EXPECT_EQ(r.failed, 2);
    EXPECT_EQ(r.written, 0);
    c.cancel = true;
    EXPECT_TRUE(BatchProcessingEngine::run(p, c).canceled);
}
TEST(CtImageProcessing, BatchStudioDirectory) {
    auto path = qEnvironmentVariable("CT_BATCH_SOURCE");
    if (path.isEmpty())
        return;
    using namespace ct::proc;
    BatchProcessingPlan p;
    p.directory = qEnvironmentVariable("CT_BATCH_RESULTS");
    for (auto &item : QDir(path).entryInfoList({"*.dcm"}, QDir::Files))
        p.inputs << item.absoluteFilePath();
    ASSERT_EQ(p.inputs.size(), 3001);
    p.extension = "tif";
    p.backend = ProcessingBackend::Cpu;
    BatchControl control;
    auto report = BatchProcessingEngine::run(p, control);
    fprintf(stderr, "full batch: %s %d files %lld ms\n", qPrintable(report.folder), report.written,
            report.ms);
    ASSERT_TRUE(report.ok()) << report.error.toStdString()
                             << QJsonDocument(report.entries.first().toObject()).toJson().constData();
    EXPECT_EQ(report.written, 3001);
}

TEST(CtImageProcessing, BatchStudioUi) {
    const auto root = qEnvironmentVariable("CT_BATCH_CAPTURES");
    if (root.isEmpty())
        return;
    ASSERT_TRUE(QDir().mkpath(root));
    QTemporaryDir temp;
    const auto path = temp.filePath("calibration.tif");
    QImage data(640, 480, QImage::Format_Grayscale16);
    for (int j = 0; j < data.height(); ++j) {
        auto row = reinterpret_cast<quint16 *>(data.scanLine(j));
        for (int i = 0; i < data.width(); ++i) {
            const auto radius = std::hypot(i - 320., j - 240.);
            row[i] = quint16(250 + std::max(0., 205. - radius) * 8 + (int(radius) % 42 < 4 ? 1200 : 0) + i);
        }
    }
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(path, data));
    for (auto lang : {"zh_CN", "en_US"}) {
        ct::i18n::installTranslators(*qApp, QString::fromLatin1(lang));
        for (int mode : {1, 2, 3, 4}) {
            ct::AppSettings::instance().setHighContrast(mode == 4);
            ct::theme::applyAppearance(mode == 4 ? 2 : mode);
            QWidget owner;
            ct::showBatchStudio(&owner, 0, {path});
            auto *studio = owner.findChild<QDialog *>("BatchStudio");
            ASSERT_NE(studio, nullptr);
            ct::showBatchStudio(&owner, 0, {}, QRect(85, 74, 312, 241));
            auto *tabs = studio->findChild<QTabWidget *>();
            ASSERT_TRUE(tabs);
            auto prefix = root + "/" + QString::fromLatin1(lang) + "-" + QString::number(mode) + "-";
            QElapsedTimer clock;
            clock.start();
            while (clock.elapsed() < 380) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            for (int i = 0; i < 5; ++i) {
                tabs->setCurrentIndex(i);
                QApplication::processEvents();
                ASSERT_TRUE(studio->grab().save(prefix + QString::number(i) + ".png"));
            }
            studio->hide();
            ct::ImageWindow win("test");
            ASSERT_TRUE(win.openFile(path));
            win.resize(1024, 610);
            win.show();
            QApplication::processEvents();
            EXPECT_TRUE(win.statusText().contains("UInt16"));
            ASSERT_TRUE(win.grab().save(prefix + "image.png"));
        }
    }
    ct::AppSettings::instance().setHighContrast(false);
    ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
}
TEST(CtImageProcessing, BatchStudioBackendParity) {
    using namespace ct::proc;
    QTemporaryDir dir;
    BatchProcessingPlan p;
    p.directory = dir.filePath("results");
    p.raw = {1280, 960, ct::io::RawPixelType::Float32};
    p.target = 1;
    p.extension = "raw";
    for (int i = 0; i < 6; ++i) {
        QFile file(dir.filePath(QString::number(i) + ".raw"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        std::vector<float> values(1280 * 960);
        for (size_t k = 0; k < values.size(); ++k)
            values[k] = float(int((k * 317 + i) % 3000000) - 500000) * .125f;
        ASSERT_EQ(file.write(reinterpret_cast<const char *>(values.data()), values.size() * 4),
                  values.size() * 4);
        p.inputs << file.fileName();
    }
    QList<QByteArray> results;
    for (int mode = 0; mode < 3; ++mode) {
        p.workers = mode == 0 ? 1 : 6;
        p.backend = mode == 2 ? ProcessingBackend::PreferCuda : ProcessingBackend::Cpu;
        BatchControl c;
        auto report = BatchProcessingEngine::run(p, c);
        ASSERT_TRUE(report.ok()) << report.error.toStdString();
        fprintf(stderr, "benchmark workers=%d backend=%s ms=%lld\n", p.workers,
                qPrintable(report.entries.first().toObject()["backend"].toString()), report.ms);
        ASSERT_EQ(report.written, 6);
        for (int i = 0; i < 6; ++i) {
            auto entry = report.entries.at(i).toObject();
            QFile file(report.folder + "/" + entry["output"].toString());
            ASSERT_TRUE(file.open(QIODevice::ReadOnly));
            if (!mode)
                results.append(file.readAll());
            else
                EXPECT_TRUE(results.at(i) == file.readAll());
            if (mode == 2 && qEnvironmentVariableIsSet("CT_REQUIRE_CUDA"))
                EXPECT_TRUE(entry["backend"].toString().startsWith("CUDA"));
        }
    }
}

TEST(CtImageProcessing, BatchStudioRecipeVolumeAndPause) {
    using namespace ct::proc;
    QTemporaryDir dir;
    BatchProcessingPlan p;
    p.directory = dir.filePath("results");
    p.extension = "png";
    p.roi = {2, 3, 20, 16};
    auto gaussian = ImageFilterRegistry::instance().find("denoise.gaussian");
    ASSERT_TRUE(gaussian);
    p.recipe.name = "Blur";
    p.recipe.steps.push_back({gaussian->id(), gaussian->displayName(), gaussian->defaultParameters()});
    QList<QImage> expected;
    for (int i = 0; i < 4; ++i) {
        auto name = dir.filePath(QString::number(i) + ".tif");
        QImage img(32, 24, QImage::Format_Grayscale16);
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 32; ++x)
                reinterpret_cast<quint16 *>(img.scanLine(y))[x] = quint16(i * 100 + x * y * 13);
        ASSERT_TRUE(ct::io::saveLosslessTiffFile(name, img));
        auto crop = img.copy(p.roi);
        auto result = ProcessingPresetStore::executeRecipe(
            cv::Mat(16, 20, CV_16U, crop.bits(), crop.bytesPerLine()), p.recipe);
        ASSERT_TRUE(result.ok);
        expected.append(result.outputImage);
        p.inputs << name;
    }
    BatchControl c;
    c.pause = true;
    BatchJobReport report;
    const auto restored = BatchProcessingPlan::fromJson(p.toJson());
    std::jthread worker([&] { report = BatchProcessingEngine::run(restored, c); });
    QThread::msleep(50);
    EXPECT_LT(c.stage, 3);
    c.pause = false;
    worker.join();
    ASSERT_TRUE(report.ok()) << report.error.toStdString()
                             << QJsonDocument(report.entries).toJson().constData();
    for (int i = 0; i < 4; ++i) {
        QImage img(report.folder + "/" + report.entries.at(i).toObject()["output"].toString());
        EXPECT_TRUE(img == expected.at(i));
    }
    p.recoverFrom = report.folder;
    const auto resumed = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(resumed.ok()) << resumed.error.toStdString();
    EXPECT_NE(resumed.folder, report.folder);
    for (auto entry : resumed.entries)
        EXPECT_FALSE(entry.toObject()["recoveredFrom"].toString().isEmpty());
    p.recoverFrom.clear();
    p.recipe = {};
    p.combine = Combine::Average;
    p.groupSize = 2;
    report = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(report.ok());
    EXPECT_EQ(report.written, 2);
    if (!ct::io::ImageCodecRegistry::extensions().contains("mha"))
        return;
    p.combine = Combine::Volume;
    p.groupSize = 0;
    p.manualGeometry = true;
    p.spacing = {.25, .5, 2.5};
    p.extension = "mha";
    report = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(report.ok()) << report.error.toStdString()
                             << QJsonDocument(report.entries).toJson().constData();
    ASSERT_EQ(report.written, 1);
    auto volume = report.folder + "/" + report.entries.at(0).toObject()["output"].toString();
    ct::io::LoadedCtImage image;
    ASSERT_TRUE(ct::io::loadCtImageFile(volume, &image, nullptr, 2));
    ASSERT_TRUE(image.native);
    EXPECT_EQ(image.sliceCount, 4);
    EXPECT_EQ(image.native->value(0, 0), 278);
    EXPECT_DOUBLE_EQ(image.native->origin[0], .5);
    EXPECT_DOUBLE_EQ(image.native->origin[1], 1.5);
    EXPECT_DOUBLE_EQ(image.native->origin[2], 5);
    p.inputs = {volume};
    p.extension = "tif";
    p.split = true;
    p.combine = Combine::Separate;
    p.manualGeometry = false;
    p.roi = {};
    p.firstZ = 1;
    p.lastZ = 2;
    report = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(report.ok()) << QJsonDocument(report.entries).toJson().constData();
    EXPECT_EQ(report.written, 2);
    p.inputs << dir.filePath("missing.tif");
    report = BatchProcessingEngine::run(p, c);
    EXPECT_FALSE(report.ok());
    EXPECT_EQ(report.written, 2);
    EXPECT_EQ(report.failed, 1);
}



TEST(CtImageProcessing, NativeNineFormatsPipelineAndDisplay) {
    using namespace ct::io;
    using namespace ct::imaging;

    const RawPixelType allTypes[] = {
        RawPixelType::UInt8,  RawPixelType::Int8,  RawPixelType::UInt16,
        RawPixelType::Int16,  RawPixelType::UInt24, RawPixelType::Int24,
        RawPixelType::UInt32, RawPixelType::Int32, RawPixelType::Float32
    };

    for (RawPixelType t : allTypes) {
        const auto info = pixelInfo(t);
        constexpr int W = 16, H = 16;
        QByteArray raw(W * H * info.bytes, Qt::Uninitialized);
        auto *dst = raw.data();
        double expectedMin = std::numeric_limits<double>::infinity();
        double expectedMax = -std::numeric_limits<double>::infinity();
        int expectedInvalid = 0;

        for (int i = 0; i < W * H; ++i) {
            quint32 bits = 0;
            if (t == RawPixelType::Float32) {
                float fv = (i == 0) ? std::numeric_limits<float>::quiet_NaN()
                           : (i == 1) ? std::numeric_limits<float>::infinity()
                           : (i == 2) ? -std::numeric_limits<float>::infinity()
                                      : static_cast<float>(i - 128) * 1.25f;
                bits = std::bit_cast<quint32>(fv);
                if (std::isfinite(fv)) {
                    expectedMin = std::min(expectedMin, double(fv));
                    expectedMax = std::max(expectedMax, double(fv));
                } else {
                    ++expectedInvalid;
                }
            } else {
                qint64 sv = 0;
                if (t == RawPixelType::UInt8) sv = i;
                else if (t == RawPixelType::Int8) sv = (i % 256) - 128;
                else if (t == RawPixelType::UInt16) sv = i * 200;
                else if (t == RawPixelType::Int16) sv = (i - 128) * 200;
                else if (t == RawPixelType::UInt24) sv = i * 50000;
                else if (t == RawPixelType::Int24) sv = (i - 128) * 50000;
                else if (t == RawPixelType::UInt32) sv = 4000000000LL + i * 1000LL;
                else if (t == RawPixelType::Int32) sv = -1500000000LL + i * 10000000LL;
                expectedMin = std::min(expectedMin, double(sv));
                expectedMax = std::max(expectedMax, double(sv));
                bits = static_cast<quint32>(sv);
            }
            for (int k = 0; k < info.bytes; ++k)
                *dst++ = static_cast<char>(bits >> (k * 8));
        }

        auto plane = unpack(reinterpret_cast<const uchar *>(raw.constData()), W, H, t, false);
        ASSERT_TRUE(plane) << info.name;
        if (t == RawPixelType::UInt16) {
            auto mut = std::make_shared<ImageDataDescriptor>(*plane);
            mut->bits = 12; // Verify validBits preserved distinctly from container bits
            plane = mut;
        }

        ImageBuffer buf = ImageBuffer::fromNativePlane(plane);
        ASSERT_FALSE(buf.isNull()) << info.name;
        EXPECT_EQ(buf.width(), W);
        EXPECT_EQ(buf.height(), H);
        EXPECT_EQ(ImageBuffer::toRawPixelType(buf.format()), t) << info.name;

        const auto stats = computeBufferStats(buf);
        ASSERT_TRUE(stats.valid) << info.name;
        EXPECT_NEAR(stats.minVal, expectedMin, 1e-4) << info.name;
        EXPECT_NEAR(stats.maxVal, expectedMax, 1e-4) << info.name;
        EXPECT_EQ(stats.invalidCount, expectedInvalid) << info.name;
        EXPECT_EQ(stats.finiteCount, W * H - expectedInvalid) << info.name;

        const auto wl = DisplayPreparationService::computeAutoWindowLevel(buf, 0.0, 1.0, 1.0, false);
        EXPECT_GT(wl.width, 0.0) << info.name;
        const QImage rendered = DisplayPreparationService::renderDisplayImage(buf, wl);
        ASSERT_EQ(rendered.width(), W) << info.name;
        ASSERT_EQ(rendered.height(), H) << info.name;
        EXPECT_EQ(rendered.format(), QImage::Format_Grayscale8);
    }
}

TEST(CtImageProcessing, ExtendedCodecsDicomDeidNiftiQformAnd24Bit) {
    using namespace ct::io;
    QTemporaryDir dir;

    // 1. DICOM de-identification & WindowCenter/Width preservation
    QString err;
    if (ImageCodecRegistry::supports(QStringLiteral("dcm"), RawPixelType::Int16)) {
        EncodedImage dcm;
        dcm.geometry.width = 16;
        dcm.geometry.height = 12;
        dcm.geometry.type = RawPixelType::Int16;
        dcm.geometry.bits = 16;
        dcm.geometry.positioned = true;
        dcm.geometry.origin = {10.0, -5.0, 2.5};
        dcm.geometry.spacing = {0.2, 0.2, 1.0};
        dcm.geometry.slope = 1.0;
        dcm.geometry.intercept = -1024.0;
        dcm.deidentify = true;
        dcm.hasWindowPreset = true;
        dcm.windowCenter = 40.0;
        dcm.windowWidth = 400.0;
        dcm.studyUid = ImageCodecRegistry::uid();
        dcm.seriesUid = ImageCodecRegistry::uid();
        dcm.bytes.resize(16 * 12 * 2);
        for (int i = 0; i < 16 * 12; ++i) {
            qint16 v = static_cast<qint16>(i * 10 - 500);
            dcm.bytes[i * 2] = static_cast<char>(v & 0xFF);
            dcm.bytes[i * 2 + 1] = static_cast<char>((v >> 8) & 0xFF);
        }
        const QString dcmPath = dir.filePath(QStringLiteral("deid.dcm"));
        ASSERT_TRUE(ImageCodecRegistry::write(dcmPath, dcm, err)) << err.toStdString();
        QFile rawDcm(dcmPath);
        ASSERT_TRUE(rawDcm.open(QIODevice::ReadOnly));
        const QByteArray rawDcmBytes = rawDcm.readAll();
        EXPECT_TRUE(rawDcmBytes.contains("ANONYMOUS"));
        EXPECT_TRUE(rawDcmBytes.contains("YES"));

        LoadedCtImage loadedDcm;
        ASSERT_TRUE(loadCtImageFile(dcmPath, &loadedDcm, &err)) << err.toStdString();
        ASSERT_TRUE(loadedDcm.native);
        EXPECT_EQ(loadedDcm.native->type, RawPixelType::Int16);
        EXPECT_NEAR(loadedDcm.native->value(0, 0), -500.0, 1e-6);
        EXPECT_NEAR(loadedDcm.native->calibrated(-500.0), -1524.0, 1e-6);
        EXPECT_TRUE(loadedDcm.native->positioned);
    }

    // 2. 24-bit big-endian & little-endian RAW round-trip
    for (RawPixelType t24 : {RawPixelType::UInt24, RawPixelType::Int24}) {
        for (bool be : {false, true}) {
            EncodedImage r24;
            r24.geometry.width = 8;
            r24.geometry.height = 6;
            r24.geometry.type = t24;
            r24.geometry.bits = 24;
            r24.bigEndian = be;
            r24.bytes.resize(8 * 6 * 3);
            for (int i = 0; i < 48; ++i) {
                qint32 v = (t24 == RawPixelType::Int24) ? (i - 24) * 300000 : i * 300000;
                quint32 u = static_cast<quint32>(v);
                r24.bytes[i * 3] = static_cast<char>(u & 0xFF);
                r24.bytes[i * 3 + 1] = static_cast<char>((u >> 8) & 0xFF);
                r24.bytes[i * 3 + 2] = static_cast<char>((u >> 16) & 0xFF);
            }
            const QString p24 = dir.filePath(QStringLiteral("test_%1_%2.raw").arg(int(t24)).arg(int(be)));
            ASSERT_TRUE(ImageCodecRegistry::write(p24, r24, err)) << err.toStdString();
            LoadedCtImage out24;
            RawImportOptions opts{8, 6, t24, be, 0, 0, 0.0};
            ASSERT_TRUE(loadRawBinaryImage(p24, opts, &out24, &err)) << err.toStdString();
            ASSERT_TRUE(out24.native);
            EXPECT_EQ(out24.native->type, t24);
            EXPECT_DOUBLE_EQ(out24.native->value(5, 3), (t24 == RawPixelType::Int24) ? (29 - 24) * 300000.0 : 29 * 300000.0);
        }
    }

    // 3. NIfTI-1 qform fallback (sform_code == 0, qform_code == 1)
    QByteArray nii(352 + 8 * 8 * 2, 0);
    auto putI32 = [&](int off, qint32 v) { std::memcpy(nii.data() + off, &v, 4); };
    auto putI16 = [&](int off, qint16 v) { std::memcpy(nii.data() + off, &v, 2); };
    auto putF32 = [&](int off, float v) { std::memcpy(nii.data() + off, &v, 4); };
    putI32(0, 348);      // sizeof_hdr
    putI16(40, 2);       // dim[0] = 2D
    putI16(42, 8);       // dim[1] = 8
    putI16(44, 8);       // dim[2] = 8
    putI16(46, 1);       // dim[3] = 1
    putI16(70, 512);     // datatype = DT_UINT16
    putI16(72, 16);      // bitpix = 16
    putF32(76, 1.0f);    // pixdim[0] = qfac = +1
    putF32(80, 0.5f);    // pixdim[1]
    putF32(84, 0.75f);   // pixdim[2]
    putF32(88, 1.25f);   // pixdim[3]
    putF32(108, 352.0f); // vox_offset
    putI16(252, 1);      // qform_code = 1
    putI16(254, 0);      // sform_code = 0 (forces qform fallback!)
    putF32(268, 12.5f);  // qoffset_x
    putF32(272, -3.5f);  // qoffset_y
    putF32(276, 7.0f);   // qoffset_z
    std::memcpy(nii.data() + 344, "n+1\0", 4);
    for (int i = 0; i < 64; ++i)
        putI16(352 + i * 2, static_cast<qint16>(i * 100));
    const QString niiPath = dir.filePath(QStringLiteral("qform_only.nii"));
    QFile nf(niiPath);
    ASSERT_TRUE(nf.open(QIODevice::WriteOnly));
    ASSERT_EQ(nf.write(nii), nii.size());
    nf.close();

    LoadedCtImage loadedNii;
    ASSERT_TRUE(loadCtImageFile(niiPath, &loadedNii, &err)) << err.toStdString();
    ASSERT_TRUE(loadedNii.native);
    EXPECT_TRUE(loadedNii.native->positioned);
    EXPECT_NEAR(loadedNii.native->spacing[0], 0.5, 1e-5);
    EXPECT_NEAR(loadedNii.native->spacing[1], 0.75, 1e-5);
    EXPECT_NEAR(loadedNii.native->origin[0], -12.5, 1e-4);
    EXPECT_NEAR(loadedNii.native->origin[1], 3.5, 1e-4);
    EXPECT_NEAR(loadedNii.native->origin[2], 7.0, 1e-4);
}

TEST(CtImageProcessing, BatchLayoutFastPathOobDisplayMapAndSignedPolicy) {
    using namespace ct::proc;
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("src/subA")));
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("src/subB")));

    // Create 2 UInt16 TIFFs (different sizes: 32x24 and 16x16)
    auto writeTif = [&](const QString &rel, int w, int h, quint16 base) {
        QImage img(w, h, QImage::Format_Grayscale16);
        for (int y = 0; y < h; ++y) {
            auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
            for (int x = 0; x < w; ++x)
                row[x] = quint16(base + x * 10 + y * 20);
        }
        const QString full = dir.filePath(rel);
        EXPECT_TRUE(saveLosslessTiffFile(full, img));
        return full;
    };
    const QString f1 = writeTif(QStringLiteral("src/subA/frame01.tif"), 32, 24, 100);
    const QString f2 = writeTif(QStringLiteral("src/subB/frame02.tif"), 16, 16, 200);

    // 1. Flat output layout (no 000001/ subfolder!) + preserveDirectoryStructure
    BatchProcessingPlan p;
    p.inputs = {f1, f2};
    p.directory = dir.filePath(QStringLiteral("out_flat"));
    p.extension = QStringLiteral("tif");
    p.target = -1;
    p.backend = ProcessingBackend::Cpu;
    BatchControl c;
    auto r = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(r.ok()) << r.error.toStdString();
    EXPECT_EQ(r.written, 2);
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/frame01.tif")));
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/frame02.tif")));
    EXPECT_FALSE(QFileInfo::exists(r.folder + QStringLiteral("/000001")));

    p.preserveDirectoryStructure = true;
    p.directory = dir.filePath(QStringLiteral("out_tree"));
    r = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(r.ok()) << r.error.toStdString();
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/subA/frame01.tif")));
    EXPECT_TRUE(QFileInfo::exists(r.folder + QStringLiteral("/subB/frame02.tif")));

    // 2. OutOfBoundsMode::Skip + inspectOutOfBounds
    p.preserveDirectoryStructure = false;
    p.roi = QRect(4, 4, 20, 16); // fits 32x24, exceeds 16x16!
    const auto oobItems = BatchProcessingEngine::inspectOutOfBounds(p);
    ASSERT_EQ(oobItems.size(), 2u);
    EXPECT_FALSE(oobItems[0].outOfBounds);
    EXPECT_TRUE(oobItems[1].outOfBounds);

    p.outOfBounds = OutOfBoundsMode::Skip;
    p.directory = dir.filePath(QStringLiteral("out_skip"));
    r = BatchProcessingEngine::run(p, c);
    ASSERT_TRUE(r.ok()) << r.error.toStdString();
    EXPECT_EQ(r.written, 1);
    EXPECT_EQ(r.skipped, 1);
    EXPECT_EQ(r.failed, 0);

    // 3. Display Mapping Export (Pseudocolor RGB24 PNG)
    BatchProcessingPlan dp;
    dp.inputs = {f1};
    dp.directory = dir.filePath(QStringLiteral("out_pseudo"));
    dp.extension = QStringLiteral("png");
    dp.backend = ProcessingBackend::Cpu;
    dp.recipe.steps.push_back({QStringLiteral("display.map"), QStringLiteral("Display Map"),
                               {{QStringLiteral("autoRange"), true},
                                {QStringLiteral("gamma"), 1.2},
                                {QStringLiteral("invert"), false},
                                {QStringLiteral("pseudocolor"), QStringLiteral("hot")}},
                               true});
    auto dr = BatchProcessingEngine::run(dp, c);
    ASSERT_TRUE(dr.ok()) << dr.error.toStdString();
    QImage pseudoOut(dr.folder + QStringLiteral("/frame01.png"));
    ASSERT_FALSE(pseudoOut.isNull());
    EXPECT_FALSE(pseudoOut.isGrayscale());

    // 4. Signed Int16 filter policy: Gaussian succeeds without clipping negatives; CLAHE explicitly rejected
    const QString signedPath = dir.filePath(QStringLiteral("signed_in.raw"));
    {
        QFile sf(signedPath);
        ASSERT_TRUE(sf.open(QIODevice::WriteOnly));
        for (int i = 0; i < 32 * 32; ++i) {
            qint16 v = static_cast<qint16>((i % 64) * 50 - 1600);
            sf.write(reinterpret_cast<const char *>(&v), 2);
        }
    }
    const bool tiffSupportsF32 = ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32);
    BatchProcessingPlan sp;
    sp.inputs = {signedPath};
    sp.raw = {32, 32, RawPixelType::Int16, false, 0};
    sp.directory = dir.filePath(QStringLiteral("out_signed"));
    sp.extension = tiffSupportsF32 ? QStringLiteral("tif") : QStringLiteral("raw");
    sp.target = int(RawPixelType::Float32);
    sp.backend = ProcessingBackend::Cpu;
    auto gauss = ImageFilterRegistry::instance().find(QStringLiteral("denoise.gaussian"));
    ASSERT_TRUE(gauss);
    sp.recipe.steps.push_back({gauss->id(), gauss->displayName(), gauss->defaultParameters(), true});
    auto sr = BatchProcessingEngine::run(sp, c);
    ASSERT_TRUE(sr.ok()) << sr.error.toStdString();
    LoadedCtImage signedOut;
    if (tiffSupportsF32) {
        ASSERT_TRUE(loadCtImageFile(sr.folder + QStringLiteral("/signed_in.tif"), &signedOut));
    } else {
        ASSERT_TRUE(loadRawBinaryImage(sr.folder + QStringLiteral("/signed_in.raw"),
                                       {32, 32, RawPixelType::Float32, false, 0, 0, 0.0}, &signedOut));
    }
    ASSERT_TRUE(signedOut.native);
    EXPECT_LT(signedOut.native->low, -100.0); // Negative values preserved without clamping to 0!

    sp.recipe.steps.clear();
    auto clahe = ImageFilterRegistry::instance().find(QStringLiteral("enhance.clahe"));
    ASSERT_TRUE(clahe);
    sp.recipe.steps.push_back({clahe->id(), clahe->displayName(), clahe->defaultParameters(), true});
    auto cr = BatchProcessingEngine::run(sp, c);
    EXPECT_FALSE(cr.ok());
    EXPECT_EQ(cr.failed, 1);

    // 5. Conversion Preview Stats (32->16 histogram + quantization error)
    BatchProcessingPlan cp;
    cp.inputs = {f1};
    cp.target = int(RawPixelType::UInt8);
    cp.mapping = Mapping::Custom;
    cp.low = 150.0;
    cp.high = 500.0;
    const auto stats = BatchProcessingEngine::analyzeConversionPreview(cp, f1);
    ASSERT_TRUE(stats.ok) << stats.error.toStdString();
    EXPECT_GT(stats.clippedLow + stats.clippedHigh, 0);
    EXPECT_GT(stats.clippedPercent, 0.0);
    EXPECT_GE(stats.rmsQuantError, 0.0);
    EXPECT_FALSE(stats.previewImage.isNull());
}

TEST(CtImageProcessing, CustomRawRvctBatchProcessing) {
    using namespace ct::proc;
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("rvct_src")));

    // Write sibling config.txt mimicking F:\CT\切割件铝\config.txt
    {
        QFile cfg(dir.filePath(QStringLiteral("config.txt")));
        ASSERT_TRUE(cfg.open(QIODevice::WriteOnly));
        cfg.write("size0.099\n128*96\n");
    }

    constexpr int W = 128, H = 96, HDR = 256;
    QStringList rvctFiles;
    for (int f = 0; f < 4; ++f) {
        const QString path = dir.filePath(QStringLiteral("rvct_src/proj_%1.rvct").arg(f, 4, 10, QLatin1Char('0')));
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        QByteArray header(HDR, 0);
        qint32 w32 = W, h32 = H;
        std::memcpy(header.data() + 80, &w32, 4);
        std::memcpy(header.data() + 84, &h32, 4);
        ASSERT_EQ(file.write(header), HDR);
        std::vector<float> payload(W * H);
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x)
                payload[static_cast<std::size_t>(y) * W + x] = 1000.0f + float(f * 500 + x * 4 + y * 3);
        }
        ASSERT_EQ(file.write(reinterpret_cast<const char *>(payload.data()), payload.size() * 4),
                  static_cast<qint64>(payload.size() * 4));
        rvctFiles << path;
    }

    // Verify smart RAW header dimension detection on .rvct
    const auto cands = guessRawImageDimensions(rvctFiles.first(), HDR, RawPixelType::Float32, false);
    ASSERT_FALSE(cands.empty());
    EXPECT_EQ(cands.front().width, W);
    EXPECT_EQ(cands.front().height, H);

    // Run full batch Float32 .rvct -> UInt16 TIFF with shared range mapping
    BatchProcessingPlan p;
    p.inputs = rvctFiles;
    p.directory = dir.filePath(QStringLiteral("rvct_out"));
    p.extension = QStringLiteral("tif");
    p.target = int(RawPixelType::UInt16);
    p.mapping = Mapping::Batch;
    p.forceRawInput = true;
    p.raw = {W, H, RawPixelType::Float32, false, HDR};
    p.backend = ProcessingBackend::Auto;

    BatchControl ctrl;
    const auto report = BatchProcessingEngine::run(p, ctrl);
    ASSERT_TRUE(report.ok()) << report.error.toStdString();
    EXPECT_EQ(report.written, 4);
    EXPECT_TRUE(QFileInfo::exists(report.folder + QStringLiteral("/proj_0000.tif")));
    EXPECT_TRUE(QFileInfo::exists(report.folder + QStringLiteral("/proj_0003.tif")));

    // Verify exact shared-range min/max and mapped pixel accuracy
    const double expLow = 1000.0;
    const double expHigh = 1000.0 + 3 * 500 + (W - 1) * 4 + (H - 1) * 3;
    LoadedCtImage checkImg;
    ASSERT_TRUE(loadCtImageFile(report.folder + QStringLiteral("/proj_0000.tif"), &checkImg));
    ASSERT_TRUE(checkImg.native);
    EXPECT_EQ(checkImg.native->type, RawPixelType::UInt16);
    EXPECT_DOUBLE_EQ(checkImg.native->value(0, 0), 0.0);
    const double vEnd = 1000.0 + (W - 1) * 4 + (H - 1) * 3;
    EXPECT_NEAR(checkImg.native->value(W - 1, H - 1),
                std::round((vEnd - expLow) / (expHigh - expLow) * 65535.0), 1.0);
}

TEST(CtImageProcessing, CudaResidentMultiOpParityAndBenchmark) {
    using namespace ct::proc;
    using namespace ct::io;
    const auto gpu = BatchProcessingEngine::queryCudaDevice();
    if (!gpu.available) {
        if (qEnvironmentVariableIsSet("CT_REQUIRE_CUDA"))
            FAIL() << "CT_REQUIRE_CUDA set but no CUDA device available";
        GTEST_SKIP() << "CUDA GPU not available";
    }

    QTemporaryDir dir;
    constexpr int W = 1024, H = 1024;
    QStringList inputs;
    for (int i = 0; i < 4; ++i) {
        QImage img(W, H, QImage::Format_Grayscale16);
        for (int y = 0; y < H; ++y) {
            auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
            for (int x = 0; x < W; ++x) {
                const double r = std::hypot(x - W * 0.5, y - H * 0.5);
                row[x] = static_cast<quint16>(
                    std::clamp(12000.0 + 20000.0 * std::exp(-r * r / 60000.0) + ((x * 37 + y * 17 + i * 53) % 800),
                               0.0, 65535.0));
            }
        }
        const QString p = dir.filePath(QStringLiteral("img_%1.tif").arg(i));
        ASSERT_TRUE(saveLosslessTiffFile(p, img));
        inputs << p;
    }

    struct CaseSpec {
        const char *label;
        QString algId;
        QVariantMap params;
        double maxDiffTol;
    };
    const std::vector<CaseSpec> cases = {
        {"denoise.mean", QStringLiteral("denoise.mean"), {{QStringLiteral("radius"), 2}}, 2.0},
        {"denoise.gaussian", QStringLiteral("denoise.gaussian"), {{QStringLiteral("sigma"), 2.0}}, 2.0},
        {"denoise.bilateral", QStringLiteral("denoise.bilateral"),
         {{QStringLiteral("diameter"), 9}, {QStringLiteral("sigmaSpace"), 3.0}, {QStringLiteral("sigmaColorNorm"), 0.08}}, 120.0},
        {"morph.open", QStringLiteral("morph.ops"),
         {{QStringLiteral("op"), QStringLiteral("open")}, {QStringLiteral("shape"), QStringLiteral("rect")}, {QStringLiteral("kernelSize"), 5}}, 2.0},
        {"enhance.invert", QStringLiteral("enhance.invert"), {}, 1.0},
        {"enhance.usm", QStringLiteral("enhance.usm"),
         {{QStringLiteral("sigma"), 1.5}, {QStringLiteral("amount"), 1.2}, {QStringLiteral("thresholdNorm"), 0.01}}, 40.0},
        {"freq.fft", QStringLiteral("freq.fft"),
         {{QStringLiteral("type"), QStringLiteral("lowpass")}, {QStringLiteral("profile"), QStringLiteral("gaussian")}, {QStringLiteral("d0Norm"), 0.25}}, 2500.0},
        {"restore.deconv.wiener", QStringLiteral("restore.deconv"),
         {{QStringLiteral("method"), QStringLiteral("wiener")}, {QStringLiteral("psfKind"), QStringLiteral("gaussian")}, {QStringLiteral("psfSigma"), 1.5}, {QStringLiteral("noiseVariance"), 0.01}}, 4000.0}
    };

    for (const auto &cs : cases) {
        BatchProcessingPlan planCpu;
        planCpu.inputs = inputs;
        planCpu.directory = dir.filePath(QStringLiteral("cpu_") + QLatin1String(cs.label));
        planCpu.extension = QStringLiteral("tif");
        planCpu.target = int(RawPixelType::UInt16);
        planCpu.workers = 8;
        planCpu.backend = ProcessingBackend::Cpu;
        planCpu.recipe.steps.push_back({cs.algId, QLatin1String(cs.label), cs.params, true});

        BatchProcessingPlan planGpu = planCpu;
        planGpu.directory = dir.filePath(QStringLiteral("gpu_") + QLatin1String(cs.label));
        planGpu.backend = ProcessingBackend::PreferCuda;

        BatchControl cCpu, cGpu;
        const auto rCpu = BatchProcessingEngine::run(planCpu, cCpu);
        const auto rGpu = BatchProcessingEngine::run(planGpu, cGpu);
        ASSERT_TRUE(rCpu.ok()) << cs.label << " CPU: " << rCpu.error.toStdString();
        ASSERT_TRUE(rGpu.ok()) << cs.label << " GPU: " << rGpu.error.toStdString();
        EXPECT_TRUE(rGpu.entries.first().toObject()[QStringLiteral("backend")].toString().startsWith(QStringLiteral("CUDA")))
            << cs.label << " backend=" << rGpu.entries.first().toObject()[QStringLiteral("backend")].toString().toStdString();

        LoadedCtImage a, b;
        ASSERT_TRUE(loadCtImageFile(rCpu.folder + QStringLiteral("/img_0.tif"), &a));
        ASSERT_TRUE(loadCtImageFile(rGpu.folder + QStringLiteral("/img_0.tif"), &b));
        double maxAbs = 0.0, sumSq = 0.0;
        // Compare interior pixels (excluding border padding variations on FFT/deconv)
        const int margin = 16;
        int n = 0;
        for (int y = margin; y < H - margin; ++y) {
            for (int x = margin; x < W - margin; ++x) {
                const double d = std::abs(a.native->value(x, y) - b.native->value(x, y));
                maxAbs = std::max(maxAbs, d);
                sumSq += d * d;
                ++n;
            }
        }
        const double rms = std::sqrt(sumSq / std::max(1, n));
        fprintf(stderr, "CUDA_PARITY %-22s CPU=%4lldms  GPU=%4lldms  RMS=%7.2f  MaxDiff=%7.2f\n",
                cs.label, rCpu.ms, rGpu.ms, rms, maxAbs);
        EXPECT_LE(rms, cs.maxDiffTol) << cs.label;
    }
}

TEST(CtImageProcessing, DirectoryModelInMemoryResort) {
    QTemporaryDir dir;
    for (int i = 0; i < 600; ++i) {
        QFile f(dir.filePath(QStringLiteral("slice_%1.dcm").arg(i, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QByteArray(i % 50 + 1, 'x'));
    }
    ct::DirectoryModel model(nullptr);
    bool busy = true;
    model.status = [&](bool b, bool) { busy = b; };
    model.open(dir.path(), false);
    QElapsedTimer t;
    t.start();
    while (busy && t.elapsed() < 5000) {
        QApplication::processEvents();
        QThread::msleep(5);
    }
    ASSERT_EQ(model.rowCount(), 600);
    EXPECT_EQ(model.data(model.index(0, 0), Qt::DisplayRole).toString(), QStringLiteral("slice_0000.dcm"));

    model.sort(0, Qt::DescendingOrder);
    t.restart();
    while (model.data(model.index(0, 0), Qt::DisplayRole).toString() != QStringLiteral("slice_0599.dcm") &&
           t.elapsed() < 3000) {
        QApplication::processEvents();
        QThread::msleep(5);
    }
    EXPECT_EQ(model.data(model.index(0, 0), Qt::DisplayRole).toString(), QStringLiteral("slice_0599.dcm"));
}

TEST(CtImageProcessing, RealDatasetsReadOnlyBenchmarks) {
    using namespace ct::proc;
    using namespace ct::io;
    const QString resultsRoot = qEnvironmentVariable("CT_BATCH_RESULTS");
    if (resultsRoot.isEmpty())
        return;

    // 1. Real ELCB dataset: 1,440 LZW-compressed UInt16 TIFFs (3079x3132)
    const QString elcbDir = qEnvironmentVariable("CT_BATCH_ELCB_SOURCE");
    if (!elcbDir.isEmpty()) {
        BatchProcessingPlan p;
        p.directory = QDir(resultsRoot).filePath(QStringLiteral("elcb"));
        for (const auto &fi : QDir(elcbDir).entryInfoList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files))
            p.inputs << fi.absoluteFilePath();
        ASSERT_GT(p.inputs.size(), 0);
        const int limit = qEnvironmentVariableIntValue("CT_BATCH_LIMIT");
        if (limit > 0 && p.inputs.size() > limit)
            p.inputs = p.inputs.mid(0, limit);
        p.extension = QStringLiteral("tif");
        p.target = -1;
        p.roi = QRect(400, 400, 1200, 1200);
        p.backend = ProcessingBackend::Auto;
        BatchControl c;
        const auto r = BatchProcessingEngine::run(p, c);
        fprintf(stderr, "REAL_ELCB count=%d written=%d failed=%d ms=%lld folder=%s\n",
                int(p.inputs.size()), r.written, r.failed, r.ms, qPrintable(r.folder));
        ASSERT_TRUE(r.ok()) << r.error.toStdString();
        EXPECT_EQ(r.written, int(p.inputs.size()));
    }

    // 2. Real Aluminum Cutout dataset: 720 custom .rvct RAW files (1263x1112 Float32 LE, 256B header)
    const QString rvctDir = qEnvironmentVariable("CT_BATCH_RVCT_SOURCE");
    if (!rvctDir.isEmpty()) {
        BatchProcessingPlan p;
        p.directory = QDir(resultsRoot).filePath(QStringLiteral("rvct"));
        for (const auto &fi : QDir(rvctDir).entryInfoList({QStringLiteral("*.rvct")}, QDir::Files))
            p.inputs << fi.absoluteFilePath();
        ASSERT_GT(p.inputs.size(), 0);
        const int limit = qEnvironmentVariableIntValue("CT_BATCH_LIMIT");
        if (limit > 0 && p.inputs.size() > limit)
            p.inputs = p.inputs.mid(0, limit);
        p.forceRawInput = true;
        p.raw = {1263, 1112, RawPixelType::Float32, false, 256};
        p.extension = QStringLiteral("tif");
        p.target = int(RawPixelType::UInt16);
        p.mapping = Mapping::Batch;
        for (int mode = 0; mode < 2; ++mode) {
            p.backend = (mode == 0) ? ProcessingBackend::Cpu : ProcessingBackend::PreferCuda;
            p.workers = 8;
            BatchControl c;
            const auto r = BatchProcessingEngine::run(p, c);
            fprintf(stderr, "REAL_RVCT mode=%s count=%d written=%d failed=%d ms=%lld backend=%s folder=%s\n",
                    mode == 0 ? "CPU" : "CUDA", int(p.inputs.size()), r.written, r.failed, r.ms,
                    qPrintable(r.entries.first().toObject()[QStringLiteral("backend")].toString()),
                    qPrintable(r.folder));
            ASSERT_TRUE(r.ok()) << r.error.toStdString();
            EXPECT_EQ(r.written, int(p.inputs.size()));
        }
    }
}



TEST(CtImageProcessing, ImageWindowStatusBarCompactToggle) {
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("compact_test.tif"));
    QImage img(320, 240, QImage::Format_Grayscale16);
    for (int y = 0; y < 240; ++y) {
        auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < 320; ++x) row[x] = quint16(1000 + x * 5 + y * 3);
    }
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(path, img));

    const bool prevPref = ct::AppSettings::instance().showFullImageStatus();
    auto restore = qScopeGuard([prevPref] {
        ct::AppSettings::instance().setShowFullImageStatus(prevPref);
    });
    ct::AppSettings::instance().setShowFullImageStatus(false);

    ct::ImageWindow win(QStringLiteral("compact_win"));
    ASSERT_TRUE(win.openFile(path));
    win.resize(1024, 600);
    win.show();
    QApplication::processEvents();

    // Default compact mode: only zoom + resolution + raw probe; W/L label hidden
    EXPECT_FALSE(win.isFullStatusVisible());
    auto *infoLbl = win.findChild<QLabel *>(QStringLiteral("ImageInfo"));
    auto *wlLbl = win.findChild<QLabel *>(QStringLiteral("ImageWL"));
    auto *toggleBtn = win.findChild<QToolButton *>(QStringLiteral("ImageStatusDetailToggle"));
    ASSERT_NE(infoLbl, nullptr);
    ASSERT_NE(wlLbl, nullptr);
    ASSERT_NE(toggleBtn, nullptr);
    EXPECT_EQ(infoLbl->text(), QStringLiteral("320 × 240"));
    EXPECT_FALSE(wlLbl->isVisible());
    EXPECT_TRUE(win.canvas()->compactProbeReadout());
    // Full metadata API still accessible even in compact UI mode
    EXPECT_TRUE(win.statusText().contains(QStringLiteral("UInt16")));

    // Toggle Details ON -> persists preference and shows full metadata & W/L
    toggleBtn->click();
    QApplication::processEvents();
    EXPECT_TRUE(win.isFullStatusVisible());
    EXPECT_TRUE(ct::AppSettings::instance().showFullImageStatus());
    EXPECT_FALSE(win.canvas()->compactProbeReadout());
    EXPECT_TRUE(wlLbl->isVisible());
    EXPECT_TRUE(infoLbl->text().contains(QStringLiteral("UInt16")));

    // Toggle back to Compact
    toggleBtn->click();
    QApplication::processEvents();
    EXPECT_FALSE(win.isFullStatusVisible());
    EXPECT_FALSE(ct::AppSettings::instance().showFullImageStatus());
    EXPECT_EQ(infoLbl->text(), QStringLiteral("320 × 240"));
    EXPECT_FALSE(wlLbl->isVisible());
}

TEST(CtImageProcessing, AutoRawDetectAndCustomFileCandidates) {
    using namespace ct::io;
    QTemporaryDir dir;
    ASSERT_TRUE(QDir(dir.path()).mkpath(QStringLiteral("Projection Data")));
    {
        QFile cfg(dir.filePath(QStringLiteral("config.txt")));
        ASSERT_TRUE(cfg.open(QIODevice::WriteOnly));
        cfg.write("size0.099\n160*120\n");
    }
    const QString rvctPath = dir.filePath(QStringLiteral("Projection Data/slice_0001.rvct"));
    {
        QFile f(rvctPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QByteArray hdr(256, 0);
        qint32 w = 160, h = 120;
        std::memcpy(hdr.data() + 80, &w, 4);
        std::memcpy(hdr.data() + 84, &h, 4);
        ASSERT_EQ(f.write(hdr), 256);
        std::vector<float> pix(160 * 120, 42.5f);
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(pix.data()), pix.size() * 4),
                  static_cast<qint64>(pix.size() * 4));
    }

    EXPECT_TRUE(isCustomRawCandidatePath(rvctPath));
    EXPECT_FALSE(isCustomRawCandidatePath(dir.filePath(QStringLiteral("config.txt"))));
    EXPECT_FALSE(isCustomRawCandidatePath(dir.filePath(QStringLiteral("notes.json"))));

    const auto det = detectCustomRawFormat(rvctPath);
    ASSERT_TRUE(det.found);
    EXPECT_TRUE(det.highConfidence);
    EXPECT_EQ(det.options.width, 160);
    EXPECT_EQ(det.options.height, 120);
    EXPECT_EQ(det.options.headerBytes, 256);
    EXPECT_EQ(det.options.pixelType, RawPixelType::Float32);
    EXPECT_NEAR(det.options.pixelSpacingMm, 0.099, 1e-6);

    LoadedCtImage loaded;
    QString err;
    ASSERT_TRUE(loadRawBinaryImage(rvctPath, det.options, &loaded, &err)) << err.toStdString();
    ASSERT_TRUE(loaded.native);
    EXPECT_NEAR(loaded.native->value(10, 10), 42.5, 1e-5);
}

TEST(CtImageProcessing, BatchRegistrationStitchAndHdrFullOptions) {
    using namespace ct::proc;
    using namespace ct::io;
    QTemporaryDir dir;

    auto makePattern = [&](const QString &name, int dx, int dy, double gain) {
        QImage img(96, 96, QImage::Format_Grayscale16);
        for (int y = 0; y < 96; ++y) {
            auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
            for (int x = 0; x < 96; ++x) {
                const double r1 = std::hypot(x - (48 + dx), y - (48 + dy));
                const double r2 = std::hypot(x - (28 + dx), y - (34 + dy));
                const double v = (5000.0 + 30000.0 * std::exp(-r1 * r1 / 180.0) +
                                  18000.0 * std::exp(-r2 * r2 / 60.0)) * gain;
                row[x] = static_cast<quint16>(std::clamp(v, 0.0, 65535.0));
            }
        }
        const QString full = dir.filePath(name);
        EXPECT_TRUE(saveLosslessTiffFile(full, img));
        return full;
    };

    BatchControl c;
    if (ct::proc::isItkBackendAvailable()) {
        // 1. Batch Registration with external fixed reference
        const QString refPath = makePattern(QStringLiteral("fixed_ref.tif"), 0, 0, 1.0);
        const QString mov1 = makePattern(QStringLiteral("mov_1.tif"), 3, -2, 1.0);
        const QString mov2 = makePattern(QStringLiteral("mov_2.tif"), -2, 3, 1.0);

        BatchProcessingPlan regPlan;
        regPlan.inputs = {mov1, mov2};
        regPlan.directory = dir.filePath(QStringLiteral("out_reg"));
        regPlan.extension = QStringLiteral("png");
        regPlan.combine = Combine::Register;
        regPlan.fixedReferencePath = refPath;
        regPlan.regTransform = int(RegistrationTransformKind::Translation);
        regPlan.regMetric = int(RegistrationMetricKind::MeanSquares);
        regPlan.regMaxIterations = 40;
        regPlan.regPyramidLevels = 2;
        regPlan.regOutputMode = int(RegistrationComparisonKind::AlignedMoving);
        auto regRep = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(regPlan.toJson()), c);
        ASSERT_TRUE(regRep.ok()) << regRep.error.toStdString();
        EXPECT_EQ(regRep.written, 2);
    }

    // 2. Batch Stitching with full options (2 groups of 2 tiles -> 2 stitched outputs)
    const QString s1 = makePattern(QStringLiteral("st_1.tif"), -8, 0, 1.0);
    const QString s2 = makePattern(QStringLiteral("st_2.tif"), 8, 0, 1.0);
    const QString s3 = makePattern(QStringLiteral("st_3.tif"), -8, 4, 1.0);
    const QString s4 = makePattern(QStringLiteral("st_4.tif"), 8, 4, 1.0);
    BatchProcessingPlan stPlan;
    stPlan.inputs = {s1, s2, s3, s4};
    stPlan.directory = dir.filePath(QStringLiteral("out_stitch"));
    stPlan.extension = QStringLiteral("tif");
    stPlan.combine = Combine::Stitch;
    stPlan.groupSize = 2;
    stPlan.stitchMode = int(StitchMode::Planar16BitHorizontal);
    stPlan.stitchBlendMode = int(StitchBlendMode::MultiBandLaplacian);
    stPlan.stitchOverlapRatio = 0.25;
    stPlan.stitchGainComp = true;
    auto stRep = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(stPlan.toJson()), c);
    ASSERT_TRUE(stRep.ok()) << stRep.error.toStdString();
    EXPECT_EQ(stRep.written, 2);

    // 3. Batch HDR Fusion with auto geometric weights & full tone curve options (2 groups of 3 -> 2 HDR outputs)
    QStringList hdrInputs;
    for (int g = 0; g < 2; ++g) {
        hdrInputs << makePattern(QStringLiteral("hdr_%1_a.tif").arg(g), 0, 0, 0.35);
        hdrInputs << makePattern(QStringLiteral("hdr_%1_b.tif").arg(g), 0, 0, 0.85);
        hdrInputs << makePattern(QStringLiteral("hdr_%1_c.tif").arg(g), 0, 0, 1.60);
    }
    BatchProcessingPlan hdrPlan;
    hdrPlan.inputs = hdrInputs;
    hdrPlan.directory = dir.filePath(QStringLiteral("out_hdr"));
    hdrPlan.extension = QStringLiteral("tif");
    hdrPlan.combine = Combine::Hdr;
    hdrPlan.groupSize = 3;
    hdrPlan.hdrMode = int(HdrFusionMode::IndustrialLinear16Bit);
    hdrPlan.hdrToneCurve = int(HdrToneCurve::LogCompress);
    hdrPlan.hdrDarkFloor = 0.02;
    hdrPlan.hdrSatCeil = 0.96;
    hdrPlan.hdrToneGamma = 1.1;
    auto hdrRep = BatchProcessingEngine::run(BatchProcessingPlan::fromJson(hdrPlan.toJson()), c);
    ASSERT_TRUE(hdrRep.ok()) << hdrRep.error.toStdString();
    EXPECT_EQ(hdrRep.written, 2);

    // 4. Native group preview buffer works cleanly for HDR
    LoadedCtImage prevLoaded;
    QString prevErr;
    ASSERT_TRUE(BatchProcessingEngine::previewGroupBuffer(hdrPlan, hdrInputs.mid(0, 3), &prevLoaded, prevErr))
        << prevErr.toStdString();
    ASSERT_TRUE(prevLoaded.native);
    EXPECT_EQ(prevLoaded.native->width, 96);
    EXPECT_EQ(prevLoaded.native->height, 96);
}

TEST(CtImageProcessing, BatchStudioEmbeddedImageWindowAndPlanTransfer) {
    using namespace ct::proc;
    QTemporaryDir dir;
    const QString imgPath = dir.filePath(QStringLiteral("sample_embed.tif"));
    QImage img(256, 192, QImage::Format_Grayscale16);
    for (int y = 0; y < 192; ++y) {
        auto *row = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < 256; ++x) row[x] = quint16(500 + x * 100 + y * 50);
    }
    ASSERT_TRUE(ct::io::saveLosslessTiffFile(imgPath, img));

    QWidget owner;
    BatchProcessingPlan preset;
    preset.inputs = {imgPath};
    preset.combine = Combine::Hdr;
    preset.hdrMode = 1;
    preset.hdrToneCurve = 2;
    preset.roi = QRect(20, 30, 100, 80);

    ct::showBatchStudioWithPlan(&owner, 3, preset);
    auto *studio = owner.findChild<QDialog *>(QStringLiteral("BatchStudio"));
    ASSERT_NE(studio, nullptr);
    auto *previewWin = dynamic_cast<ct::ImageWindow *>(
        studio->findChild<QWidget *>(QStringLiteral("BatchPreviewImageWindow")));
    ASSERT_NE(previewWin, nullptr);

    QElapsedTimer t;
    t.start();
    while (!previewWin->hasImage() && t.elapsed() < 3000) {
        QApplication::processEvents();
        QThread::msleep(10);
    }
    ASSERT_TRUE(previewWin->hasImage());
    EXPECT_EQ(previewWin->canvas()->imageSize(), QSize(256, 192));
    // Native 16-bit precision preserved inside BatchStudio preview!
    ASSERT_TRUE(previewWin->canvas()->activeBuffer().native);
    EXPECT_EQ(previewWin->canvas()->activeBuffer().native->type, ct::io::RawPixelType::UInt16);
}

TEST(CtImageProcessing, Pr8ReviewP0P1Regressions) {
    using namespace ct::io;
    using namespace ct::imaging;
    using namespace ct::proc;

    // 1. P0 #1: Float32 unpack must ignore validBits<32 and never apply integer bitmask/sign-extension
    {
        std::array<float, 4> vals = {-1234.5f, 0.25f, 42.75f, 99999.5f};
        auto plane = unpack(reinterpret_cast<const uchar *>(vals.data()), 2, 2,
                            RawPixelType::Float32, false, /*valid=*/16);
        ASSERT_TRUE(plane);
        EXPECT_EQ(plane->bits, 32);
        EXPECT_NEAR(plane->value(0, 0), -1234.5, 1e-4);
        EXPECT_NEAR(plane->value(1, 0), 0.25, 1e-6);
        EXPECT_NEAR(plane->value(0, 1), 42.75, 1e-6);
        EXPECT_NEAR(plane->value(1, 1), 99999.5, 1e-2);
        cv::Mat f32(2, 2, CV_32FC1, vals.data());
        auto buf = ImageBuffer::fromCvMatCopy(f32);
        EXPECT_EQ(buf.validBits(), 32);
    }

    // 2. P0 #2: withNativeMetadata on >65,536 px Float32 produces valid non-black toQImage() & safe OOB value()
    {
        cv::Mat bigF32(300, 300, CV_32FC1);
        for (int y = 0; y < 300; ++y)
            for (int x = 0; x < 300; ++x)
                bigF32.at<float>(y, x) = -1.0f + 2.0f * static_cast<float>(x) / 299.0f;
        auto buf = ImageBuffer::fromCvMatCopy(bigF32).withNativeMetadata();
        ASSERT_TRUE(buf.native);
        EXPECT_DOUBLE_EQ(buf.native->value(-1, 0), 0.0);
        EXPECT_DOUBLE_EQ(buf.native->value(9999, 9999), 0.0);
        const QImage disp = buf.toQImage();
        ASSERT_FALSE(disp.isNull());
        const auto *row = reinterpret_cast<const quint16 *>(disp.constScanLine(150));
        EXPECT_EQ(row[0], 0);
        EXPECT_GT(row[299], 60000);
    }

    // 3. P0 #3: computeDetailedHistogramSync without native descriptor handles Int8/Int16 safely & preserves rangeMin
    {
        cv::Mat s16(16, 16, CV_16SC1);
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                s16.at<qint16>(y, x) = static_cast<qint16>(-2000 + (y * 16 + x) * 20);
        auto buf = ImageBuffer::fromCvMatCopy(s16);
        ASSERT_FALSE(buf.native);
        const auto h = DisplayPreparationService::computeDetailedHistogramSync(buf, 64, std::nullopt);
        ASSERT_TRUE(h.valid);
        EXPECT_LT(h.minVal, -1900.0);
        EXPECT_LT(h.rangeMin, -1900.0);
        EXPECT_GT(h.maxVal, 3000.0);

        cv::Mat s8(8, 8, CV_8SC1);
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x)
                s8.at<qint8>(y, x) = static_cast<qint8>(-60 + (y * 8 + x) * 2);
        auto buf8 = ImageBuffer::fromCvMatCopy(s8);
        const auto h8 = DisplayPreparationService::computeDetailedHistogramSync(buf8, 32, std::nullopt);
        ASSERT_TRUE(h8.valid);
        EXPECT_NEAR(h8.minVal, -60.0, 1e-6);
        EXPECT_NEAR(h8.rangeMin, -60.0, 1e-6);
    }

    // 4. P0 #8: Destroying DirectoryModel immediately after async sort() must not crash (no UAF)
    {
        QTemporaryDir d;
        ASSERT_TRUE(d.isValid());
        for (int i = 0; i < 64; ++i) {
            QFile f(d.filePath(QStringLiteral("file_%1.raw").arg(i)));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("ab");
        }
        {
            ct::DirectoryModel model(nullptr);
            model.open(d.path(), false);
            QElapsedTimer t;
            t.start();
            while (model.rowCount() < 64 && t.elapsed() < 3000) {
                QApplication::processEvents();
                QThread::msleep(5);
            }
            model.sort(0, Qt::DescendingOrder);
            // Destroy immediately while QThreadPool sort may still be in flight
        }
        QThreadPool::globalInstance()->waitForDone(3000);
        QApplication::processEvents();
    }

    // 5. P1 #6: Duplicate basenames including pre-existing _000001 suffix must not collide
    {
        QTemporaryDir d;
        ASSERT_TRUE(QDir(d.path()).mkpath(QStringLiteral("a")));
        ASSERT_TRUE(QDir(d.path()).mkpath(QStringLiteral("b")));
        auto mk = [&](const QString &rel) {
            QImage im(16, 16, QImage::Format_Grayscale8);
            im.fill(42);
            const QString full = d.filePath(rel);
            EXPECT_TRUE(im.save(full, "PNG"));
            return full;
        };
        const QString p1 = mk(QStringLiteral("a/img.png"));
        const QString p2 = mk(QStringLiteral("b/img.png"));
        const QString p3 = mk(QStringLiteral("a/img_000002.png"));
        BatchProcessingPlan plan;
        plan.inputs = {p1, p2, p3};
        plan.directory = d.filePath(QStringLiteral("out_dedup"));
        plan.extension = QStringLiteral("png");
        plan.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto rep = BatchProcessingEngine::run(plan, ctrl);
        ASSERT_TRUE(rep.ok()) << rep.error.toStdString();
        EXPECT_EQ(rep.written, 3);
        const QStringList outs = QDir(rep.folder).entryList({QStringLiteral("*.png")}, QDir::Files);
        EXPECT_EQ(outs.size(), 3);
    }

    // 6. P1 #8: Unknown headerless binary file must NOT be marked highConfidence by detectCustomRawFormat
    {
        QTemporaryDir d;
        const QString binPath = d.filePath(QStringLiteral("mystery.bin"));
        QFile f(binPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QByteArray payload(64 * 64 * 4, '\x5a'); // square 64x64 Float32 size, no header, no config.txt
        ASSERT_EQ(f.write(payload), payload.size());
        f.close();
        const auto det = detectCustomRawFormat(binPath);
        EXPECT_FALSE(det.highConfidence);
    }

    // 7. Round-2 P2 #2: All-NaN Float32 descriptor still produces a valid display QImage (does not refuse to open)
    {
        std::array<float, 4> nans = {
            std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()
        };
        auto plane = unpack(reinterpret_cast<const uchar *>(nans.data()), 2, 2, RawPixelType::Float32, false);
        ASSERT_TRUE(plane);
        EXPECT_EQ(plane->finite, 0);
        EXPECT_EQ(plane->invalid, 4);
        EXPECT_FALSE(plane->display().isNull());
    }

    // 8. Round-2 P2 #1: extractLineProfile normalizes mean/stdDev by validSamples and sets valid=false on all-NaN
    {
        cv::Mat m(8, 16, CV_32FC1, cv::Scalar(100.0f));
        for (int x = 0; x < 8; ++x) m.at<float>(4, x) = std::numeric_limits<float>::quiet_NaN();
        const auto prof = extractLineProfile(m, QPointF(0.0, 4.0), QPointF(15.0, 4.0), 1, 0.0);
        ASSERT_TRUE(prof.valid);
        EXPECT_NEAR(prof.meanVal, 100.0, 1e-6);
        EXPECT_NEAR(prof.stdDev, 0.0, 1e-6);

        cv::Mat allNan(8, 8, CV_32FC1, cv::Scalar(std::numeric_limits<float>::quiet_NaN()));
        const auto badProf = extractLineProfile(allNan, QPointF(0.0, 4.0), QPointF(7.0, 4.0), 1, 0.0);
        EXPECT_FALSE(badProf.valid);
    }

    // 9. Round-2 P1 #2: Mixed pixel types (UInt16 + Float32) under Mapping::Batch must use shared batch range
    {
        QTemporaryDir d;
        const QString f0 = d.filePath(QStringLiteral("00_u16.tif"));
        const QString f1 = d.filePath(QStringLiteral("01_f32.raw"));
        QImage u16(16, 16, QImage::Format_Grayscale16);
        u16.fill(1000);
        ASSERT_TRUE(saveLosslessTiffFile(f0, u16));
        QFile rf(f1);
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
        for (int i = 0; i < 16 * 16; ++i) {
            float v = (i < 128) ? 2000.0f : 3000.0f;
            rf.write(reinterpret_cast<const char *>(&v), 4);
        }
        rf.close();

        BatchProcessingPlan bp;
        bp.inputs = {f0, f1};
        bp.raw = {16, 16, RawPixelType::Float32, false, 0};
        bp.directory = d.filePath(QStringLiteral("out_mixed"));
        bp.extension = QStringLiteral("png");
        bp.target = int(RawPixelType::UInt16);
        bp.mapping = Mapping::Batch;
        bp.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto rep = BatchProcessingEngine::run(bp, ctrl);
        ASSERT_TRUE(rep.ok()) << rep.error.toStdString();
        EXPECT_EQ(rep.written, 2);
        // Shared range must cover [1000, 3000] across both files (not per-slice [2000, 3000] for f1!)
        LoadedCtImage out1;
        ASSERT_TRUE(loadCtImageFile(rep.folder + QStringLiteral("/01_f32.png"), &out1));
        ASSERT_TRUE(out1.native);
        // Under shared [1000, 3000], value 2000 maps to ~32768 (mid-gray); under per-slice [2000, 3000] it would be 0!
        EXPECT_GT(out1.native->value(0, 0), 25000.0);
    }
}

namespace {
int readClassicTiffTagU32(const QString &path, quint16 targetTag, int defaultVal) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return -1;
    const QByteArray b = f.readAll();
    if (b.size() < 8 || b[0] != 'I' || b[1] != 'I') return -1;
    auto u16 = [&](qsizetype off) -> quint16 {
        return static_cast<quint16>(static_cast<uchar>(b[off]) | (static_cast<uchar>(b[off + 1]) << 8));
    };
    auto u32 = [&](qsizetype off) -> quint32 {
        return static_cast<quint32>(static_cast<uchar>(b[off])) |
               (static_cast<quint32>(static_cast<uchar>(b[off + 1])) << 8) |
               (static_cast<quint32>(static_cast<uchar>(b[off + 2])) << 16) |
               (static_cast<quint32>(static_cast<uchar>(b[off + 3])) << 24);
    };
    if (u16(2) != 42) return -1;
    const qsizetype ifd = static_cast<qsizetype>(u32(4));
    if (ifd + 2 > b.size()) return -1;
    const int count = u16(ifd);
    for (int i = 0; i < count; ++i) {
        const qsizetype e = ifd + 2 + i * 12;
        if (e + 12 > b.size()) break;
        if (u16(e) == targetTag) {
            const quint16 typ = u16(e + 2);
            return (typ == 3) ? int(u16(e + 8)) : int(u32(e + 8));
        }
    }
    return defaultVal;
}
} // namespace

TEST(CtImageProcessing, UncompressedOutputFastVerifyAndHighMemoryBudget) {
    using namespace ct::io;
    using namespace ct::proc;

    auto readTiffCompressionTag = [](const QString &path) -> int {
        return readClassicTiffTagU32(path, 259, 1);
    };

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // 1. Uncompressed UInt16 TIFF with spatial metadata round-trip + fast verifyHeader
    {
        constexpr int W = 64, H = 48;
        QByteArray pix(W * H * 2, Qt::Uninitialized);
        for (int i = 0; i < W * H; ++i) {
            const quint16 v = static_cast<quint16>((i * 37) % 4096);
            pix[2 * i] = static_cast<char>(v & 0xFF);
            pix[2 * i + 1] = static_cast<char>((v >> 8) & 0xFF);
        }
        EncodedImage enc;
        enc.geometry.width = W;
        enc.geometry.height = H;
        enc.geometry.type = RawPixelType::UInt16;
        enc.geometry.bits = 12;
        enc.geometry.spacing = {0.25, 0.25, 0.5};
        enc.geometry.origin = {10.5, -20.25, 3.0};
        enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        enc.geometry.positioned = true;
        enc.geometry.slope = 1.5;
        enc.geometry.intercept = -1024.0;
        enc.bytes = pix;
        enc.depth = 1;

        const QString tifPath = dir.filePath(QStringLiteral("uncomp_u16.tif"));
        QString err;
        ASSERT_TRUE(ImageCodecRegistry::write(tifPath, enc, err)) << err.toStdString();
        EXPECT_EQ(readTiffCompressionTag(tifPath), 1); // COMPRESSION_NONE
        EXPECT_GE(QFileInfo(tifPath).size(), pix.size());
        EXPECT_TRUE(ImageCodecRegistry::verifyHeader(tifPath, enc, err)) << err.toStdString();

        // Reload and confirm pixel-exact & spatial metadata round-trip
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(tifPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_EQ(loaded.native->width, W);
        EXPECT_EQ(loaded.native->height, H);
        EXPECT_EQ(loaded.native->type, RawPixelType::UInt16);
        EXPECT_EQ(loaded.native->bits, 12);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), static_cast<double>(((3 * W + 5) * 37) % 4096));
        if (ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32)) {
            EXPECT_TRUE(loaded.native->positioned);
            EXPECT_NEAR(loaded.native->origin[0], 10.5, 1e-5);
            EXPECT_NEAR(loaded.native->origin[1], -20.25, 1e-5);
            EXPECT_NEAR(loaded.native->slope, 1.5, 1e-5);
            EXPECT_NEAR(loaded.native->intercept, -1024.0, 1e-5);
        }

        // Truncated file MUST fail verifyHeader
        const QString badPath = dir.filePath(QStringLiteral("trunc.tif"));
        {
            QFile src(tifPath), dst(badPath);
            ASSERT_TRUE(src.open(QIODevice::ReadOnly) && dst.open(QIODevice::WriteOnly));
            dst.write(src.read(128));
        }
        EXPECT_FALSE(ImageCodecRegistry::verifyHeader(badPath, enc, err));
    }

    // 2. Uncompressed MHA & NII volumes (when extended ITK IO is enabled)
    if (ImageCodecRegistry::extensions().contains(QStringLiteral("mha"))) {
        constexpr int W = 16, H = 16, D = 3;
        EncodedImage enc;
        enc.geometry.width = W;
        enc.geometry.height = H;
        enc.geometry.type = RawPixelType::UInt16;
        enc.geometry.bits = 16;
        enc.geometry.spacing = {0.5, 0.5, 1.0};
        enc.geometry.origin = {0, 0, 0};
        enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        enc.geometry.positioned = true;
        enc.depth = D;
        enc.bytes = QByteArray(W * H * D * 2, '\x2a');

        const QString mhaPath = dir.filePath(QStringLiteral("vol_uncomp.mha"));
        QString err;
        ASSERT_TRUE(ImageCodecRegistry::write(mhaPath, enc, err)) << err.toStdString();
        EXPECT_GE(QFileInfo(mhaPath).size(), enc.bytes.size());
        EXPECT_TRUE(ImageCodecRegistry::verifyHeader(mhaPath, enc, err)) << err.toStdString();
        QFile mf(mhaPath);
        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
        const QByteArray hdr = mf.read(1024);
        EXPECT_FALSE(hdr.contains("CompressedData = True"));

        const QString niiPath = dir.filePath(QStringLiteral("vol_uncomp.nii"));
        ASSERT_TRUE(ImageCodecRegistry::write(niiPath, enc, err)) << err.toStdString();
        EXPECT_GE(QFileInfo(niiPath).size(), enc.bytes.size() + 348);
        EXPECT_TRUE(ImageCodecRegistry::verifyHeader(niiPath, enc, err)) << err.toStdString();
    }

    // 3. BatchProcessingPlan serialization & validation for memoryBudgetPercent (up to 90%) & verifyPixels
    {
        BatchProcessingPlan p;
        p.inputs = {dir.filePath(QStringLiteral("uncomp_u16.tif"))};
        p.directory = dir.filePath(QStringLiteral("out_fast"));
        p.extension = QStringLiteral("tif");
        p.memoryBudgetPercent = 90;
        p.verifyPixels = false;
        p.workers = 8;
        const auto rt = BatchProcessingPlan::fromJson(p.toJson());
        EXPECT_EQ(rt.memoryBudgetPercent, 90);
        EXPECT_FALSE(rt.verifyPixels);

        BatchControl ctrl;
        const auto fastRep = BatchProcessingEngine::run(rt, ctrl);
        ASSERT_TRUE(fastRep.ok()) << fastRep.error.toStdString();
        EXPECT_EQ(fastRep.written, 1);
        EXPECT_EQ(readTiffCompressionTag(fastRep.folder + QStringLiteral("/uncomp_u16.tif")), 1);

        // Strict pixel readback verification mode
        BatchProcessingPlan strictP = rt;
        strictP.directory = dir.filePath(QStringLiteral("out_strict"));
        strictP.verifyPixels = true;
        const auto strictRt = BatchProcessingPlan::fromJson(strictP.toJson());
        EXPECT_TRUE(strictRt.verifyPixels);
        const auto strictRep = BatchProcessingEngine::run(strictRt, ctrl);
        ASSERT_TRUE(strictRep.ok()) << strictRep.error.toStdString();
        EXPECT_EQ(strictRep.written, 1);
        EXPECT_EQ(readTiffCompressionTag(strictRep.folder + QStringLiteral("/uncomp_u16.tif")), 1);

        // Out-of-range memoryBudgetPercent (> 90 or < 10) must be rejected cleanly
        BatchProcessingPlan badP = rt;
        badP.directory = dir.filePath(QStringLiteral("out_bad_mem"));
        badP.memoryBudgetPercent = 95;
        const auto badRep = BatchProcessingEngine::run(badP, ctrl);
        EXPECT_FALSE(badRep.ok());
        EXPECT_FALSE(badRep.error.isEmpty());
    }
}

TEST(CtImageProcessing, HighThroughputPrefetchInMemoryTwoStageAndPartialRoiParity) {
    using namespace ct::io;
    using namespace ct::proc;

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    constexpr int W = 96, H = 80;
    const QRect roi(17, 13, 41, 35);

    // 1. Partial-ROI decode & in-memory prefetched decode parity for RAW Float32, TIFF UInt16, and DICOM UInt16
    {
        // 1a. RAW Float32 (with 64-byte header)
        const QString rawPath = dir.filePath(QStringLiteral("roi_src.raw"));
        QByteArray rawFile(64 + W * H * 4, '\0');
        auto *fPtr = reinterpret_cast<float *>(rawFile.data() + 64);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                fPtr[y * W + x] = float(x * 1.25 - y * 0.75 + 10.0);
        {
            QFile f(rawPath);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(rawFile), rawFile.size());
        }
        RawImportOptions rawOpts{W, H, RawPixelType::Float32, false, 64, 0, 0.2};
        const ImageDecodeOptions batchOpts = ImageDecodeOptions::forBatch(roi);

        LoadedCtImage fromDiskRoi, fromMemRoi, fullRef;
        bool diskApplied = false, memApplied = false;
        QString err;
        ASSERT_TRUE(loadRawBinaryImage(rawPath, rawOpts, &fullRef, &err)) << err.toStdString();
        ASSERT_TRUE(loadRawBinaryImage(rawPath, rawOpts, &fromDiskRoi, &err, batchOpts, &diskApplied))
            << err.toStdString();
        ASSERT_TRUE(loadRawBinaryImage(rawPath, rawOpts, &fromMemRoi, &err,
                                       ImageDecodeOptions::forBatch(roi, &rawFile), &memApplied))
            << err.toStdString();
        EXPECT_TRUE(diskApplied);
        EXPECT_TRUE(memApplied);
        EXPECT_TRUE(fromDiskRoi.image.isNull()); // Skipped useless display() in batch decode
        EXPECT_TRUE(fromMemRoi.image.isNull());
        ASSERT_TRUE(fromDiskRoi.native && fromMemRoi.native && fullRef.native);
        EXPECT_EQ(fromDiskRoi.native->width, roi.width());
        EXPECT_EQ(fromDiskRoi.native->height, roi.height());
        for (int y = 0; y < roi.height(); ++y) {
            for (int x = 0; x < roi.width(); ++x) {
                const double refV = fullRef.native->value(roi.x() + x, roi.y() + y);
                EXPECT_DOUBLE_EQ(fromDiskRoi.native->value(x, y), refV);
                EXPECT_DOUBLE_EQ(fromMemRoi.native->value(x, y), refV);
            }
        }

        // 1b. Uncompressed TIFF UInt16 with spatial metadata
        QByteArray u16Bytes(W * H * 2, Qt::Uninitialized);
        auto *u16Ptr = reinterpret_cast<quint16 *>(u16Bytes.data());
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                u16Ptr[y * W + x] = static_cast<quint16>((y * 131 + x * 17) & 0xFFFF);
        EncodedImage encTif;
        encTif.geometry.width = W;
        encTif.geometry.height = H;
        encTif.geometry.type = RawPixelType::UInt16;
        encTif.geometry.bits = 16;
        encTif.geometry.spacing = {0.5, 0.25, 1.0};
        encTif.geometry.origin = {10.0, 20.0, 30.0};
        encTif.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        encTif.geometry.positioned = true;
        encTif.bytes = u16Bytes;
        const QString tifPath = dir.filePath(QStringLiteral("roi_src.tif"));
        ASSERT_TRUE(ImageCodecRegistry::write(tifPath, encTif, err)) << err.toStdString();
        QByteArray tifFileBytes;
        {
            QFile tf(tifPath);
            ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
            tifFileBytes = tf.readAll();
        }
        LoadedCtImage tifDiskRoi, tifMemRoi;
        bool tifDiskApplied = false, tifMemApplied = false;
        ASSERT_TRUE(loadCtImageFile(tifPath, &tifDiskRoi, &err, 0, batchOpts, &tifDiskApplied))
            << err.toStdString();
        ASSERT_TRUE(loadCtImageFile(tifPath, &tifMemRoi, &err, 0,
                                    ImageDecodeOptions::forBatch(roi, &tifFileBytes), &tifMemApplied))
            << err.toStdString();
        if (ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32)) {
            EXPECT_TRUE(tifDiskApplied);
            EXPECT_TRUE(tifMemApplied);
            EXPECT_EQ(tifDiskRoi.native->width, roi.width());
            EXPECT_EQ(tifMemRoi.native->height, roi.height());
            EXPECT_NEAR(tifMemRoi.native->origin[0], 10.0 + roi.x() * 0.5, 1e-5);
            EXPECT_NEAR(tifMemRoi.native->origin[1], 20.0 + roi.y() * 0.25, 1e-5);
            for (int y = 0; y < roi.height(); ++y) {
                for (int x = 0; x < roi.width(); ++x) {
                    const double expV = double(((roi.y() + y) * 131 + (roi.x() + x) * 17) & 0xFFFF);
                    EXPECT_DOUBLE_EQ(tifDiskRoi.native->value(x, y), expV);
                    EXPECT_DOUBLE_EQ(tifMemRoi.native->value(x, y), expV);
                }
            }
        }

        // 1c. DICOM UInt16 partial-ROI decode (disk & prefetched memory)
        if (ImageCodecRegistry::supports(QStringLiteral("dcm"), RawPixelType::UInt16)) {
            const QString dcmPath = dir.filePath(QStringLiteral("roi_src.dcm"));
            ASSERT_TRUE(ImageCodecRegistry::write(dcmPath, encTif, err)) << err.toStdString();
            QByteArray dcmBytes;
            {
                QFile df(dcmPath);
                ASSERT_TRUE(df.open(QIODevice::ReadOnly));
                dcmBytes = df.readAll();
            }
            LoadedCtImage dcmDiskRoi, dcmMemRoi;
            bool dcmDiskApplied = false, dcmMemApplied = false;
            ASSERT_TRUE(loadCtImageFile(dcmPath, &dcmDiskRoi, &err, 0, batchOpts, &dcmDiskApplied))
                << err.toStdString();
            ASSERT_TRUE(loadCtImageFile(dcmPath, &dcmMemRoi, &err, 0,
                                        ImageDecodeOptions::forBatch(roi, &dcmBytes), &dcmMemApplied))
                << err.toStdString();
            EXPECT_TRUE(dcmDiskApplied);
            EXPECT_TRUE(dcmMemApplied);
            EXPECT_EQ(dcmDiskRoi.native->width, roi.width());
            EXPECT_EQ(dcmMemRoi.native->height, roi.height());
            EXPECT_NEAR(dcmMemRoi.native->origin[0], 10.0 + roi.x() * 0.5, 1e-4);
            EXPECT_NEAR(dcmMemRoi.native->origin[1], 20.0 + roi.y() * 0.25, 1e-4);
            EXPECT_DOUBLE_EQ(dcmDiskRoi.native->value(7, 5), double(((roi.y() + 5) * 131 + (roi.x() + 7) * 17) & 0xFFFF));
            EXPECT_DOUBLE_EQ(dcmMemRoi.native->value(7, 5), double(((roi.y() + 5) * 131 + (roi.x() + 7) * 17) & 0xFFFF));
        }
    }

    // 2. Zero-copy direct native convert + ROI crop for Int16 (with negatives) & homogeneous RAW UInt16->UInt16
    {
        QStringList rawInputs;
        for (int idx = 0; idx < 3; ++idx) {
            const QString p = dir.filePath(QStringLiteral("homog_%1.raw").arg(idx));
            QByteArray buf(W * H * 2, Qt::Uninitialized);
            auto *dst = reinterpret_cast<quint16 *>(buf.data());
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x)
                    dst[y * W + x] = static_cast<quint16>(1000 + idx * 500 + y * 5 + x);
            QFile f(p);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(buf), buf.size());
            rawInputs << p;
        }
        BatchProcessingPlan plan;
        plan.inputs = rawInputs;
        plan.forceRawInput = true;
        plan.raw = {W, H, RawPixelType::UInt16, false, 0};
        plan.directory = dir.filePath(QStringLiteral("out_homog_roi"));
        plan.extension = QStringLiteral("tif");
        plan.target = int(RawPixelType::UInt16); // Explicit same target on homogeneous RAW must stay single-stage!
        plan.mapping = Mapping::Batch;
        plan.roi = roi;
        plan.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto rep = BatchProcessingEngine::run(plan, ctrl);
        ASSERT_TRUE(rep.ok()) << rep.error.toStdString();
        EXPECT_EQ(rep.written, 3);
        EXPECT_EQ(rep.entries.first().toObject()[QStringLiteral("backend")].toString(),
                  QStringLiteral("CPU (zero-copy)"));
        LoadedCtImage out0;
        ASSERT_TRUE(loadCtImageFile(rep.folder + QStringLiteral("/homog_0.tif"), &out0));
        ASSERT_TRUE(out0.native);
        EXPECT_EQ(out0.native->width, roi.width());
        EXPECT_EQ(out0.native->height, roi.height());
        EXPECT_DOUBLE_EQ(out0.native->value(3, 4), double(1000 + (roi.y() + 4) * 5 + (roi.x() + 3)));
    }

    // 3. Two-stage full in-memory residence (Float32 -> UInt16 shared batch range) CPU vs CUDA exact parity
    {
        QStringList f32Inputs;
        for (int idx = 0; idx < 4; ++idx) {
            const QString p = dir.filePath(QStringLiteral("f32_%1.raw").arg(idx));
            QByteArray buf(W * H * 4, Qt::Uninitialized);
            auto *dst = reinterpret_cast<float *>(buf.data());
            for (int i = 0; i < W * H; ++i)
                dst[i] = float(idx * 25.0 + (i % 100) * 0.5);
            QFile f(p);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(buf), buf.size());
            f32Inputs << p;
        }
        BatchProcessingPlan basePlan;
        basePlan.inputs = f32Inputs;
        basePlan.forceRawInput = true;
        basePlan.raw = {W, H, RawPixelType::Float32, false, 0};
        basePlan.extension = QStringLiteral("tif");
        basePlan.target = int(RawPixelType::UInt16);
        basePlan.mapping = Mapping::Batch;
        basePlan.roi = roi;
        basePlan.memoryBudgetPercent = 90;
        basePlan.workers = 4;

        BatchProcessingPlan cpuPlan = basePlan;
        cpuPlan.directory = dir.filePath(QStringLiteral("out_mem2s_cpu"));
        cpuPlan.backend = ProcessingBackend::Cpu;
        BatchControl ctrl;
        const auto cpuRep = BatchProcessingEngine::run(cpuPlan, ctrl);
        ASSERT_TRUE(cpuRep.ok()) << cpuRep.error.toStdString();
        EXPECT_EQ(cpuRep.written, 4);
        // No .cache-* directory should exist under in-memory residence
        EXPECT_TRUE(QDir(cpuRep.folder).entryList({QStringLiteral(".cache-*")}, QDir::Dirs | QDir::Hidden).isEmpty());

        if (BatchProcessingEngine::queryCudaDevice().available) {
            BatchProcessingPlan gpuPlan = basePlan;
            gpuPlan.directory = dir.filePath(QStringLiteral("out_mem2s_gpu"));
            gpuPlan.backend = ProcessingBackend::PreferCuda;
            const auto gpuRep = BatchProcessingEngine::run(gpuPlan, ctrl);
            ASSERT_TRUE(gpuRep.ok()) << gpuRep.error.toStdString();
            EXPECT_EQ(gpuRep.written, 4);
            EXPECT_TRUE(gpuRep.entries.first().toObject()[QStringLiteral("backend")].toString().startsWith(QStringLiteral("CUDA")));
            for (int idx = 0; idx < 4; ++idx) {
                LoadedCtImage cImg, gImg;
                ASSERT_TRUE(loadCtImageFile(cpuRep.folder + QStringLiteral("/f32_%1.tif").arg(idx), &cImg));
                ASSERT_TRUE(loadCtImageFile(gpuRep.folder + QStringLiteral("/f32_%1.tif").arg(idx), &gImg));
                ASSERT_TRUE(cImg.native && gImg.native);
                EXPECT_EQ(cImg.native->width, gImg.native->width);
                EXPECT_EQ(cImg.native->height, gImg.native->height);
                EXPECT_EQ(cImg.native->counts, gImg.native->counts);
            }
        }
    }
}

#ifdef _WIN32
#include <qt_windows.h>
#endif

TEST(CtImageProcessing, CrossCodePageUnicodePathsAndLiveRgbPreviewResize) {
    using namespace ct::io;
    using namespace ct::proc;

    // 1. Cross-codepage Unicode directory (Chinese + Japanese + Korean + Greek + Cyrillic)
    QTemporaryDir root;
    ASSERT_TRUE(root.isValid());
#if defined(_WIN32) && defined(_MSC_VER)
    EXPECT_EQ(GetACP(), static_cast<UINT>(CP_UTF8));
#endif
    const QString uniSub = QString::fromUtf8("测试_日本語_한국어_Ελληνικά_Кириллица");
    const QString uniDir = root.filePath(uniSub);
    ASSERT_TRUE(QDir().mkpath(uniDir));

    constexpr int W = 32, H = 24;
    QByteArray pix(W * H * 2, Qt::Uninitialized);
    auto *p16 = reinterpret_cast<quint16 *>(pix.data());
    for (int i = 0; i < W * H; ++i)
        p16[i] = static_cast<quint16>(1000 + i * 31);

    EncodedImage enc;
    enc.geometry.width = W;
    enc.geometry.height = H;
    enc.geometry.type = RawPixelType::UInt16;
    enc.geometry.bits = 16;
    enc.geometry.spacing = {0.5, 0.5, 1.0};
    enc.geometry.origin = {1.0, 2.0, 3.0};
    enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    enc.geometry.positioned = true;
    enc.bytes = pix;
    enc.depth = 1;

    QString err;
    const QString tifPath = QDir(uniDir).filePath(QString::fromUtf8("切片_画像.tif"));
    ASSERT_TRUE(ImageCodecRegistry::write(tifPath, enc, err)) << err.toStdString();
    ASSERT_TRUE(ImageCodecRegistry::verifyHeader(tifPath, enc, err)) << err.toStdString();
    {
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(tifPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), double(1000 + (3 * W + 5) * 31));
    }

    if (ImageCodecRegistry::supports(QStringLiteral("dcm"), RawPixelType::UInt16)) {
        const QString dcmPath = QDir(uniDir).filePath(QString::fromUtf8("断层_데이터_Δ.dcm"));
        ASSERT_TRUE(ImageCodecRegistry::write(dcmPath, enc, err)) << err.toStdString();
        ASSERT_TRUE(ImageCodecRegistry::verifyHeader(dcmPath, enc, err)) << err.toStdString();
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(dcmPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), double(1000 + (3 * W + 5) * 31));
    }

    if (ImageCodecRegistry::extensions().contains(QStringLiteral("mha"))) {
        const QString mhaPath = QDir(uniDir).filePath(QString::fromUtf8("体数据_ボリューム_Ω.mha"));
        ASSERT_TRUE(ImageCodecRegistry::write(mhaPath, enc, err)) << err.toStdString();
        ASSERT_TRUE(ImageCodecRegistry::verifyHeader(mhaPath, enc, err)) << err.toStdString();
        LoadedCtImage loaded;
        ASSERT_TRUE(loadCtImageFile(mhaPath, &loaded, &err)) << err.toStdString();
        ASSERT_TRUE(loaded.native);
        EXPECT_DOUBLE_EQ(loaded.native->value(5, 3), double(1000 + (3 * W + 5) * 31));

        const QString niiPath = QDir(uniDir).filePath(QString::fromUtf8("体数据_데이터_Φ.nii"));
        ASSERT_TRUE(ImageCodecRegistry::write(niiPath, enc, err)) << err.toStdString();
        ASSERT_TRUE(ImageCodecRegistry::verifyHeader(niiPath, enc, err)) << err.toStdString();
        LoadedCtImage loadedNii;
        ASSERT_TRUE(loadCtImageFile(niiPath, &loadedNii, &err)) << err.toStdString();
        ASSERT_TRUE(loadedNii.native);
        EXPECT_DOUBLE_EQ(loadedNii.native->value(5, 3), double(1000 + (3 * W + 5) * 31));
    }

    // 2. Standalone ScaledRgbPreviewWidget live resize (independent of headless CI desktop bounds)
    {
        ct::detail::ScaledRgbPreviewWidget widget;
        QImage rgb(32, 24, QImage::Format_RGB888);
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 32; ++x)
                rgb.setPixelColor(x, y, QColor(240, 80, 20));
        widget.setImage(rgb);
        widget.resize(240, 200);
        const QImage smallGrab = widget.grab().toImage();
        ASSERT_FALSE(smallGrab.isNull());
        // QWidget sizes are logical pixels; grab() includes the screen's DPR.
        EXPECT_EQ(smallGrab.deviceIndependentSize().toSize().width(), 240);

        widget.resize(520, 380);
        const QImage largeGrab = widget.grab().toImage();
        ASSERT_FALSE(largeGrab.isNull());
        EXPECT_EQ(largeGrab.deviceIndependentSize().toSize().width(), 520);
        EXPECT_GT(largeGrab.width(), smallGrab.width());
        EXPECT_GT(largeGrab.height(), smallGrab.height());
        const QRgb centerPx = largeGrab.pixel(largeGrab.width() / 2, largeGrab.height() / 2);
        EXPECT_GT(qRed(centerPx), qBlue(centerPx) + 50);
    }

    // 3. BatchStudio end-to-end RGB preview + Clear resets RGB preview back to ImageWindow
    {
        QWidget owner;
        BatchProcessingPlan plan;
        plan.inputs = {tifPath};
        plan.recipe.steps.push_back(
            {QStringLiteral("display.map"), QStringLiteral("Display Map"),
             FilterParameterMap{{QStringLiteral("pseudocolor"), QStringLiteral("hot")},
                                {QStringLiteral("autoRange"), true}},
             true});
        ct::showBatchStudioWithPlan(&owner, 2, plan);
        auto *studio = owner.findChild<QDialog *>(QStringLiteral("BatchStudio"));
        ASSERT_NE(studio, nullptr);
        studio->resize(760, 520);
        studio->show();
        auto *rgbWidget = studio->findChild<QWidget *>(QStringLiteral("BatchRgbPreviewWidget"));
        ASSERT_NE(rgbWidget, nullptr);

        // Switch preview combo to "Result" (index 1)
        for (auto *cb : studio->findChildren<QComboBox *>()) {
            if (cb->count() == 3 &&
                (cb->itemText(0).contains(QStringLiteral("Original")) ||
                 cb->itemText(0).contains(QStringLiteral("原图")))) {
                cb->setCurrentIndex(1);
                break;
            }
        }
        QElapsedTimer waitTimer;
        waitTimer.start();
        while (waitTimer.elapsed() < 5000 && !rgbWidget->isVisible()) {
            QApplication::processEvents();
            QThread::msleep(10);
        }
        ASSERT_TRUE(rgbWidget->isVisible());
        const QImage grabImg = rgbWidget->grab().toImage();
        ASSERT_FALSE(grabImg.isNull());

        // Verify hot-pseudocolor RGB pixels actually painted (non-grayscale colored pixels exist in center)
        bool hasColoredPixel = false;
        const int cy = grabImg.height() / 2;
        for (int x = grabImg.width() / 4; x < (grabImg.width() * 3) / 4; ++x) {
            const QRgb c = grabImg.pixel(x, cy);
            if (qRed(c) != qGreen(c) || qGreen(c) != qBlue(c)) {
                hasColoredPixel = true;
                break;
            }
        }
        EXPECT_TRUE(hasColoredPixel);

        // Clearing file list must hide rgbWidget and reset stale RGB preview (P2 #5)
        for (auto *act : studio->findChildren<QAction *>()) {
            if (act->text().contains(QStringLiteral("Clear")) || act->text().contains(QStringLiteral("清空"))) {
                act->trigger();
                break;
            }
        }
        QApplication::processEvents();
        EXPECT_FALSE(rgbWidget->isVisible());
        studio->hide();
    }
}

TEST(CtImageProcessing, Pr8Round4ReviewRegressions) {
    using namespace ct::io;
    using namespace ct::proc;

    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());

    // 1. P1 #1: previewBuffer(..., false) & preview(..., false) must preserve stats and non-black display
    {
        constexpr int W = 32, H = 24;
        QByteArray rawF32(W * H * 4, Qt::Uninitialized);
        auto *fp = reinterpret_cast<float *>(rawF32.data());
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x)
                fp[y * W + x] = float(10.0 + x * 2.5 + y * 1.5);
        const QString rawPath = dir.filePath(QStringLiteral("prev_src.raw"));
        {
            QFile f(rawPath);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            ASSERT_EQ(f.write(rawF32), rawF32.size());
        }
        BatchProcessingPlan plan;
        plan.forceRawInput = true;
        plan.raw = {W, H, RawPixelType::Float32, false, 0};

        LoadedCtImage origBuf;
        QString info;
        ASSERT_TRUE(BatchProcessingEngine::previewBuffer(plan, rawPath, &origBuf, info, /*result=*/false));
        ASSERT_TRUE(origBuf.native);
        EXPECT_GT(origBuf.native->high, origBuf.native->low);
        EXPECT_FALSE(origBuf.image.isNull());
        EXPECT_NEAR(origBuf.native->low, 10.0, 1e-4);

        const QImage origGray = BatchProcessingEngine::preview(plan, rawPath, info, /*result=*/false);
        ASSERT_FALSE(origGray.isNull());
        int maxVal = 0;
        for (int y = 0; y < origGray.height(); ++y)
            for (int x = 0; x < origGray.width(); ++x)
                maxVal = std::max(maxVal, qGray(origGray.pixel(x, y)));
        EXPECT_GT(maxVal, 200);

        // P2 #4: buildDisplayImage=true with computeStats=false must still produce non-null display image
        ImageDecodeOptions opt;
        opt.buildDisplayImage = true;
        opt.computeStats = false;
        LoadedCtImage loadedOpt;
        QString err;
        ASSERT_TRUE(loadRawBinaryImage(rawPath, plan.raw, &loadedOpt, &err, opt, nullptr)) << err.toStdString();
        EXPECT_FALSE(loadedOpt.image.isNull());
        EXPECT_GT(loadedOpt.native->high, loadedOpt.native->low);
    }

    // 2. P1 #2: Compressed multi-row-strip TIFF partial ROI decode with roi.y() % rowsPerStrip != 0
    if (ImageCodecRegistry::supports(QStringLiteral("tif"), RawPixelType::Float32)) {
        constexpr int W = 96, H = 96;
        QImage g16(W, H, QImage::Format_Grayscale16);
        auto expectedVal = [](int x, int y) -> quint16 {
            return static_cast<quint16>(((y / 2) * 197 + (x / 4) * 31 + (x & 3)) & 0xFFFF);
        };
        for (int y = 0; y < H; ++y) {
            auto *row = reinterpret_cast<quint16 *>(g16.scanLine(y));
            for (int x = 0; x < W; ++x)
                row[x] = expectedVal(x, y);
        }
        const QString lzwTif = dir.filePath(QStringLiteral("compressed_lzw.tif"));
        QImageWriter writer(lzwTif, "tiff");
        writer.setCompression(1); // LZW compressed multi-row strips via qtiff
        ASSERT_TRUE(writer.write(g16)) << writer.errorString().toStdString();
        EXPECT_NE(readClassicTiffTagU32(lzwTif, 259, 1), 1); // Confirm genuinely compressed TIFF
        EXPECT_GT(readClassicTiffTagU32(lzwTif, 278, 1), 1); // Confirm multi-row strips (RowsPerStrip > 1)

        // Choose odd yStart=19 (not aligned to multi-row LZW strip boundaries!)
        const QRect roi(13, 19, 41, 37);
        LoadedCtImage roiImg;
        bool roiApplied = false;
        QString err;
        ASSERT_TRUE(loadCtImageFile(lzwTif, &roiImg, &err, 0, ImageDecodeOptions::forBatch(roi), &roiApplied))
            << err.toStdString();
        EXPECT_TRUE(roiApplied);
        ASSERT_TRUE(roiImg.native);
        EXPECT_EQ(roiImg.native->width, roi.width());
        EXPECT_EQ(roiImg.native->height, roi.height());
        for (int y = 0; y < roi.height(); ++y) {
            for (int x = 0; x < roi.width(); ++x) {
                EXPECT_DOUBLE_EQ(roiImg.native->value(x, y), double(expectedVal(roi.x() + x, roi.y() + y)));
            }
        }
    }

    // 3. P1 #3: BoundedFilePrefetcher stopped while paused must exit cleanly without deadlock
    {
        BatchControl ctrl;
        ctrl.pause = true;
        BatchProcessingPlan plan;
        const QStringList paths = {dir.filePath(QStringLiteral("missing_0.raw")),
                                   dir.filePath(QStringLiteral("missing_1.raw"))};
        const std::vector<bool> errs = {false, false};
        QElapsedTimer t;
        t.start();
        {
            detail::BoundedFilePrefetcher prefetcher(paths, errs, plan, ctrl, 32LL << 20);
            QThread::msleep(30);
            prefetcher.stop();
        }
        EXPECT_LT(t.elapsed(), 2000);
    }

    // 4. P2 #1: verifyHeader rejects corrupt PNG and truncated .mhd companion .raw
    {
        EncodedImage enc;
        enc.geometry.width = 16;
        enc.geometry.height = 16;
        enc.geometry.type = RawPixelType::UInt8;
        enc.geometry.bits = 8;
        enc.geometry.spacing = {1.0, 1.0, 1.0};
        enc.geometry.origin = {0, 0, 0};
        enc.geometry.axes = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        enc.geometry.positioned = true;
        enc.depth = 1;
        enc.bytes = QByteArray(16 * 16, '\x55');

        const QString corruptPng = dir.filePath(QStringLiteral("corrupt.png"));
        {
            QFile f(corruptPng);
            ASSERT_TRUE(f.open(QIODevice::WriteOnly));
            f.write("NOT_A_VALID_PNG_STREAM");
        }
        QString err;
        EXPECT_FALSE(ImageCodecRegistry::verifyHeader(corruptPng, enc, err));

        if (ImageCodecRegistry::extensions().contains(QStringLiteral("mhd"))) {
            const QString mhdPath = dir.filePath(QStringLiteral("check_raw.mhd"));
            ASSERT_TRUE(ImageCodecRegistry::write(mhdPath, enc, err)) << err.toStdString();
            EXPECT_TRUE(ImageCodecRegistry::verifyHeader(mhdPath, enc, err)) << err.toStdString();
            // Truncate companion .raw -> verifyHeader MUST fail!
            const QString rawCompanion = dir.filePath(QStringLiteral("check_raw.raw"));
            ASSERT_TRUE(QFileInfo::exists(rawCompanion));
            {
                QFile rf(rawCompanion);
                ASSERT_TRUE(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
                rf.write("short", 5);
            }
            EXPECT_FALSE(ImageCodecRegistry::verifyHeader(mhdPath, enc, err));
        }
    }
}

TEST(CtBatch, ConcurrentRawPublishNeverReplacesWinner) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    for (int trial = 0; trial < 10; ++trial) {
        const auto path = dir.filePath(QString::number(trial) + ".raw");
        std::barrier both(2);
        bool ok[2]{};
        QString errors[2];
        auto publish = [&](int index) {
            ct::io::EncodedImage image;
            image.geometry.width = image.geometry.height = 1024;
            image.bytes = QByteArray(2 * 1024 * 1024, char('A' + index));
            both.arrive_and_wait();
            ok[index] = ct::io::ImageCodecRegistry::write(path, image, errors[index]);
        };
        std::thread a(publish, 0), b(publish, 1);
        a.join();
        b.join();
        ASSERT_NE(ok[0], ok[1]);
        EXPECT_FALSE(errors[ok[0] ? 1 : 0].isEmpty());
        QFile result(path);
        ASSERT_TRUE(result.open(QIODevice::ReadOnly));
        EXPECT_TRUE(result.readAll() == QByteArray(2 * 1024 * 1024, ok[0] ? 'A' : 'B'));
    }
    EXPECT_EQ(QDir(dir.path()).entryList(QDir::Files | QDir::Hidden).size(), 10);
}
