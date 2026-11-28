#pragma once

#include <QImage>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ct::proc {

// Lossless bridge between Qt grayscale QImage (Mono8 / Mono16) and OpenCV cv::Mat
// (CV_8UC1 / CV_16UC1), honoring QImage::bytesPerLine() row padding.
inline cv::Mat qImageToCvMatCopy(const QImage &image) {
    if (image.isNull()) return {};
    if (image.format() == QImage::Format_Grayscale16) {
        cv::Mat out(image.height(), image.width(), CV_16UC1);
        for (int y = 0; y < image.height(); ++y) {
            std::memcpy(out.ptr<std::uint16_t>(y),
                        image.constScanLine(y),
                        static_cast<std::size_t>(image.width()) * sizeof(std::uint16_t));
        }
        return out;
    }
    const QImage gray = (image.format() == QImage::Format_Grayscale8)
                            ? image
                            : image.convertToFormat(QImage::Format_Grayscale8);
    cv::Mat out(gray.height(), gray.width(), CV_8UC1);
    for (int y = 0; y < gray.height(); ++y) {
        std::memcpy(out.ptr<std::uint8_t>(y),
                    gray.constScanLine(y),
                    static_cast<std::size_t>(gray.width()));
    }
    return out;
}

inline QImage cvMatToQImageCopy(const cv::Mat &mat) {
    if (mat.empty()) return {};
    cv::Mat gray = mat;
    if (gray.channels() > 1) {
        cv::cvtColor(gray, gray, cv::COLOR_BGR2GRAY);
    }
    if (gray.depth() == CV_16U) {
        QImage out(gray.cols, gray.rows, QImage::Format_Grayscale16);
        for (int y = 0; y < gray.rows; ++y) {
            std::memcpy(out.scanLine(y),
                        gray.ptr<std::uint16_t>(y),
                        static_cast<std::size_t>(gray.cols) * sizeof(std::uint16_t));
        }
        return out;
    }
    cv::Mat u8;
    if (gray.depth() == CV_8U) {
        u8 = gray;
    } else {
        gray.convertTo(u8, CV_8U);
    }
    QImage out(u8.cols, u8.rows, QImage::Format_Grayscale8);
    for (int y = 0; y < u8.rows; ++y) {
        std::memcpy(out.scanLine(y), u8.ptr<std::uint8_t>(y),
                    static_cast<std::size_t>(u8.cols));
    }
    return out;
}

inline double dynamicRangeMax(const cv::Mat &mat) noexcept {
    return (mat.depth() == CV_16U) ? 65535.0 : 255.0;
}

// Immerkaer (1996) fast 3x3 Laplacian MAD robust Gaussian noise sigma estimator.
// Returns noise standard deviation in native image intensity units (0..255 or 0..65535).
inline double estimateNoiseSigma(const cv::Mat &src) {
    if (src.empty() || src.rows < 4 || src.cols < 4) return 0.0;
    cv::Mat f32;
    src.convertTo(f32, CV_32F);
    static const cv::Mat kImmerkaer = (cv::Mat_<float>(3, 3) <<
        1.0f, -2.0f,  1.0f,
       -2.0f,  4.0f, -2.0f,
        1.0f, -2.0f,  1.0f);
    cv::Mat resp;
    cv::filter2D(f32, resp, CV_32F, kImmerkaer, cv::Point(-1, -1), 0.0,
                 cv::BORDER_REFLECT_101);

    // Compute MAD over interior pixels (subsampled if huge for O(1ms) latency)
    const int stepY = std::max(1, resp.rows / 256);
    const int stepX = std::max(1, resp.cols / 256);
    std::vector<float> absVals;
    absVals.reserve(static_cast<std::size_t>((resp.rows / stepY) * (resp.cols / stepX)));
    for (int y = 1; y < resp.rows - 1; y += stepY) {
        const float *row = resp.ptr<float>(y);
        for (int x = 1; x < resp.cols - 1; x += stepX) {
            absVals.push_back(std::abs(row[x]));
        }
    }
    if (absVals.empty()) return 0.0;
    const std::size_t mid = absVals.size() / 2;
    std::nth_element(absVals.begin(), absVals.begin() + static_cast<std::ptrdiff_t>(mid),
                     absVals.end());
    // Standard deviation of Immerkaer kernel response to unit Gaussian noise is 6.0;
    // MAD = 0.67448975 * sigma_resp -> sigma = MAD / (0.67448975 * 6.0).
    return static_cast<double>(absVals[mid]) / (0.67448975 * 6.0);
}

} // namespace ct::proc
