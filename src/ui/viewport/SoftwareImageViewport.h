#pragma once

#include "ui/viewport/IImageViewportRenderer.h"

#include <QWidget>

namespace ct::ui {

class SoftwareImageViewport final : public QWidget, public IImageViewportRenderer {
    Q_OBJECT
public:
    explicit SoftwareImageViewport(QWidget *parent = nullptr);
    ~SoftwareImageViewport() override = default;

    ViewportBackendKind backendKind() const noexcept override {
        return ViewportBackendKind::Software;
    }
    QString backendName() const override {
        return QStringLiteral("Software QPainter");
    }
    QWidget *surfaceWidget() override { return this; }

    void setSourceBuffer(const imaging::ImageBuffer &buffer) override;
    void setRenderParams(const ViewportRenderParams &params) override;
    void setOverlayPainter(OverlayPaintFn fn) override;
    void requestRepaint() override;
    void releaseGpuResources() override {}

    bool isHardwareAccelerated() const noexcept override { return false; }
    std::uint64_t uploadedBufferId() const noexcept override { return sourceBuffer_.bufferId(); }
    std::uint64_t textureUploadCount() const noexcept override { return uploadCount_; }
    std::uint64_t glContextResetCount() const noexcept override { return 0; }
    QImage captureRenderedFrame() override;

protected:
    void paintEvent(QPaintEvent *event) override;

private:
    QImage buildStyledImageIfNeeded() const;

    imaging::ImageBuffer sourceBuffer_;
    ViewportRenderParams params_;
    OverlayPaintFn overlayPainter_;
    std::uint64_t uploadCount_ = 0;
};

} // namespace ct::ui
