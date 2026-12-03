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
        cv::cvtColor(gray, gray, gray.channels() == 4 ? cv::COLOR_BGRA2GRAY : cv::COLOR_BGR2GRAY);
    }
    if (gray.depth() == CV_16U) {
        QImage out(gray.cols, gray.rows, QImage::Format_Grayscale16);
        if (out.isNull()) return {};
        for (int y = 0; y < gray.rows; ++y) {
            std::memcpy(out.scanLine(y),
                        gray.ptr<std::uint16_t>(y),
                        static_cast<std::size_t>(gray.cols) * sizeof(std::uint16_t));
        }
        return out;
    }
    if (gray.depth() == CV_32F || gray.depth() == CV_64F) {
        cv::Mat f32;
        gray.convertTo(f32, CV_32F);
        double mn = 0.0, mx = 0.0;
        bool hasFinite = false;
        for (int y = 0; y < f32.rows; ++y) {
            float *row = f32.ptr<float>(y);
            for (int x = 0; x < f32.cols; ++x) {
                if (!std::isfinite(row[x])) {
                    row[x] = 0.0f;
                    continue;
                }
                const double v = static_cast<double>(row[x]);
                if (!hasFinite) {
                    mn = mx = v;
                    hasFinite = true;
                } else {
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
            }
        }
        cv::Mat u16;
        if (!hasFinite) {
            u16 = cv::Mat::zeros(f32.size(), CV_16UC1);
        } else if (mx <= 1.0001 && mn >= -0.0001) {
            cv::Mat clamped;
            cv::max(f32, 0.0f, clamped);
            cv::min(clamped, 1.0f, clamped);
            clamped.convertTo(u16, CV_16U, 65535.0);
        } else if (mn >= 0.0 && mx <= 65535.0) {
            f32.convertTo(u16, CV_16U);
        } else {
            const double span = mx - mn;
            if (span > 1e-12 && std::isfinite(span)) {
                cv::Mat norm = (f32 - static_cast<float>(mn)) * static_cast<float>(65535.0 / span);
                cv::max(norm, 0.0f, norm);
                cv::min(norm, 65535.0f, norm);
                norm.convertTo(u16, CV_16U);
            } else {
                u16 = cv::Mat::zeros(f32.size(), CV_16UC1);
            }
        }
        QImage out(u16.cols, u16.rows, QImage::Format_Grayscale16);
        if (out.isNull()) return {};
        for (int y = 0; y < u16.rows; ++y) {
            std::memcpy(out.scanLine(y), u16.ptr<std::uint16_t>(y),
                        static_cast<std::size_t>(u16.cols) * sizeof(std::uint16_t));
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
    if (out.isNull()) return {};
    for (int y = 0; y < u8.rows; ++y) {
        std::memcpy(out.scanLine(y), u8.ptr<std::uint8_t>(y),
                    static_cast<std::size_t>(u8.cols));
    }
    return out;
}

inline void sanitizeNonFinite(cv::Mat &mat, double replacement = 0.0) {
    if (mat.empty()) return;
    if (mat.depth() == CV_32F) {
        const float rep = static_cast<float>(replacement);
        const int cols = mat.cols * mat.channels();
        for (int y = 0; y < mat.rows; ++y) {
            float *row = mat.ptr<float>(y);
            for (int x = 0; x < cols; ++x) {
                if (!std::isfinite(row[x])) row[x] = rep;
            }
        }
    } else if (mat.depth() == CV_64F) {
        const int cols = mat.cols * mat.channels();
        for (int y = 0; y < mat.rows; ++y) {
            double *row = mat.ptr<double>(y);
            for (int x = 0; x < cols; ++x) {
                if (!std::isfinite(row[x])) row[x] = replacement;
            }
        }
    }
}

inline double dynamicRangeMax(const cv::Mat &mat) noexcept {
    if (mat.depth() == CV_16U) return 65535.0;
    if (mat.depth() == CV_8U) return 255.0;
    if ((mat.depth() == CV_32F || mat.depth() == CV_64F) && !mat.empty()) {
        double maxFinite = 0.0;
        bool anyFinite = false;
        const int stepY = std::max(1, mat.rows / 128);
        const int stepX = std::max(1, mat.cols / 128);
        for (int y = 0; y < mat.rows; y += stepY) {
            for (int x = 0; x < mat.cols; x += stepX) {
                const double v = (mat.depth() == CV_32F)
                                     ? static_cast<double>(mat.ptr<float>(y)[x])
                                     : mat.ptr<double>(y)[x];
                if (std::isfinite(v)) {
                    anyFinite = true;
                    if (v > maxFinite) maxFinite = v;
                }
            }
        }
        if (!anyFinite) return 65535.0;
        if (maxFinite <= 1.0001) return 1.0;
        return std::max(65535.0, maxFinite);
    }
    return 255.0;
}

// Immerkaer (1996) fast 3x3 Laplacian MAD robust Gaussian noise sigma estimator.
// Returns noise standard deviation in native image intensity units (0..255, 0..65535, or float).
inline double estimateNoiseSigma(const cv::Mat &src) {
    if (src.empty() || src.rows < 4 || src.cols < 4) return 0.0;
    cv::Mat gray = src;
    if (gray.channels() > 1) {
        cv::cvtColor(gray, gray, gray.channels() == 4 ? cv::COLOR_BGRA2GRAY : cv::COLOR_BGR2GRAY);
    }
    cv::Mat f32;
    gray.convertTo(f32, CV_32F);
    static const cv::Mat kImmerkaer = (cv::Mat_<float>(3, 3) <<
        1.0f, -2.0f,  1.0f,
       -2.0f,  4.0f, -2.0f,
        1.0f, -2.0f,  1.0f);
    cv::Mat resp;
    cv::filter2D(f32, resp, CV_32F, kImmerkaer, cv::Point(-1, -1), 0.0,
                 cv::BORDER_REFLECT_101);

    // Compute MAD over interior pixels (subsampled if huge for O(1ms) latency; skip non-finite)
    const int stepY = std::max(1, resp.rows / 256);
    const int stepX = std::max(1, resp.cols / 256);
    std::vector<float> absVals;
    absVals.reserve(static_cast<std::size_t>((resp.rows / stepY) * (resp.cols / stepX)));
    for (int y = 1; y < resp.rows - 1; y += stepY) {
        const float *row = resp.ptr<float>(y);
        for (int x = 1; x < resp.cols - 1; x += stepX) {
            if (std::isfinite(row[x])) {
                absVals.push_back(std::abs(row[x]));
            }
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
