#pragma once

// One independent image window. A single instance owns exactly one ImageCanvas
// and one view state; the docking system only moves this widget around, so
// floating or re-docking never reloads the image.

#include "ImageCanvas.h"
#include "ImageSaveDialog.h"

#include <QJsonObject>
#include <QString>
#include <QWidget>

#include <functional>

class QLabel;
class QScrollBar;
class QResizeEvent;
class QToolBar;
class QToolButton;

namespace ct {

class ImageWindow final : public QWidget {
public:
    enum class SourceKind { None, File, Sample, LiveStream };

    explicit ImageWindow(QString id, QWidget *parent = nullptr);

    QString id() const { return id_; }
    bool hasImage() const;
    bool hasError() const { return hasError_; }

    bool openFile(const QString &path, const QString &title = QString(),
                  QString *error = nullptr);
    bool openSample(int index, QString *error = nullptr);
    void updateLiveStreamFrame(int width, int height,
                               const std::uint16_t *pixels,
                               int validBits,
                               const QString &streamTitle,
                               const QString &streamMeta);
    bool restoreSource(const QJsonObject &source, QString *error = nullptr);
    QJsonObject sourceDescriptor() const;

    QJsonObject viewStateJson() const;
    void restoreViewState(const QJsonObject &state);

    QString displayTitle() const;
    void setDisplayTitle(const QString &title);
    QString sourcePath() const { return sourcePath_; }
    SourceKind sourceKind() const { return sourceKind_; }
    int sampleIndex() const { return sampleIndex_; }
    QString statusText() const;
    ImageCanvas *canvas() const { return canvas_; }

    void openFileDialog();
    bool saveImageAs(QString *error = nullptr);
    bool saveImageToPath(const QString &path, ImageSaveContent content,
                         QString *error = nullptr);
    QString suggestedSavePath() const;
    void applyDisplaySettings();

    std::function<void()> onTitleChanged;
    std::function<void()> onCloseRequested;
    std::function<void()> onFocusRequested;

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void buildUi();
    void applyInvert();
    void resetWindowLevel();
    void updateStatus();
    void updateScrollBars();
    void updateStatusPresentation();
    void setErrorStatus(const QString &detail);
    void notifyTitleChanged();

    QString id_;
    QString title_;
    QString sourcePath_;
    QString statusError_;
    QString infoText_;
    QString probeText_;
    QString liveStreamMeta_;
    SourceKind sourceKind_ = SourceKind::None;
    int sampleIndex_ = -1;
    bool hasError_ = false;
    bool syncingScrollBars_ = false;

    ImageCanvas *canvas_ = nullptr;
    QToolBar *toolbar_ = nullptr;
    QToolButton *invert_ = nullptr;
    QToolButton *histToggle_ = nullptr;
    QLabel *infoLabel_ = nullptr;
    QLabel *wlLabel_ = nullptr;
    QLabel *satLabel_ = nullptr;
    QLabel *zoomLabel_ = nullptr;
    QLabel *probeLabel_ = nullptr;
    QScrollBar *verticalScroll_ = nullptr;
    QScrollBar *horizontalScroll_ = nullptr;
    QWidget *scrollCorner_ = nullptr;
};

} // namespace ct
