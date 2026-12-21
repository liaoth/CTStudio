#pragma once

#include "processing/CvQtBridge.h"
#include "processing/ImageFilterFramework.h"

#include <QCoreApplication>
#include <opencv2/core.hpp>

#include <chrono>
#include <utility>

namespace ct::proc::detail {

using Clock = std::chrono::steady_clock;

inline double elapsedMsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

inline FilterExecutionResult finalizeFilterResult(const IImageFilterAlgorithm &algo,
                                                  const cv::Mat &input,
                                                  cv::Mat output,
                                                  Clock::time_point t0,
                                                  bool skipQImageCopy = false,
                                                  const QString &extra = {},
                                                  bool includeNoiseSummary = false) {
    FilterExecutionResult res;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.elapsedMs = elapsedMsSince(t0);
    res.sigmaBefore = estimateNoiseSigma(input);
    res.sigmaAfter = estimateNoiseSigma(output);
    res.outputMat = std::move(output);
    if (!skipQImageCopy) {
        res.outputImage = cvMatToQImageCopy(res.outputMat);
    }
    res.ok = !res.outputMat.empty();
    if (!extra.isEmpty()) {
        res.summary = extra;
    } else if (includeNoiseSummary) {
        res.summary = QStringLiteral("%1 · %2 ms · σ: %3 → %4")
                          .arg(algo.displayName())
                          .arg(res.elapsedMs, 0, 'f', 1)
                          .arg(res.sigmaBefore, 0, 'f', 1)
                          .arg(res.sigmaAfter, 0, 'f', 1);
    } else {
        res.summary = QStringLiteral("%1 · %2 ms")
                          .arg(algo.displayName())
                          .arg(res.elapsedMs, 0, 'f', 1);
    }
    return res;
}

inline FilterExecutionResult canceledFilterResult(const IImageFilterAlgorithm &algo,
                                                  Clock::time_point t0) {
    FilterExecutionResult res;
    res.ok = false;
    res.canceled = true;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.elapsedMs = elapsedMsSince(t0);
    res.errorMessage = QCoreApplication::translate("CtStudio", "Operation canceled");
    return res;
}

inline FilterExecutionResult errorFilterResult(const IImageFilterAlgorithm &algo,
                                               const QString &msg) {
    FilterExecutionResult res;
    res.ok = false;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.errorMessage = msg;
    return res;
}

inline cv::Mat blendWithOriginal(const cv::Mat &orig, const cv::Mat &proc, double blend) {
    if (blend >= 0.999) return proc;
    if (blend <= 0.001) return orig.clone();
    cv::Mat out;
    cv::addWeighted(proc, blend, orig, 1.0 - blend, 0.0, out, orig.depth());
    return out;
}

} // namespace ct::proc::detail
