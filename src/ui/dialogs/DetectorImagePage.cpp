#include "DetectorImagePage.h"
#include "acquisition/AcquisitionRuntime.h"
#include "ui/components/UiPrimitives.h"
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QFormLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>
#include <algorithm>

namespace ct {
namespace {
QString trImage(const char *s) { return QCoreApplication::translate("CtStudio", s); }
class RoiView final : public QWidget {
    QRectF area;
    QPoint first;
    bool dragging = false;
    QPoint pixel(QPointF p) const {
        return {qBound(0, int((p.x() - area.left()) * full.width() / area.width()), full.width() - 1),
                qBound(0, int((p.y() - area.top()) * full.height() / area.height()), full.height() - 1)};
    }

  public:
    QSize full;
    QRect selection;
    QImage image;
    std::function<void(QRect)> selected;
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), palette().base());
        if (full.isEmpty())
            return;
        const QSizeF extent = QSizeF(full).scaled(size(), Qt::KeepAspectRatio);
        area = QRectF(QPointF((width() - extent.width()) / 2, (height() - extent.height()) / 2), extent);
        if (!image.isNull())
            p.drawImage(area, image);
        else {
            p.setPen(palette().mid().color());
            p.drawRect(area.adjusted(0, 0, -1, -1));
            p.setPen(palette().text().color());
            p.drawText(area, Qt::AlignCenter, trImage("No full frame at this resolution"));
        }
        if (selection.isEmpty())
            return;
        const auto sx = area.width() / full.width(), sy = area.height() / full.height();
        QRectF r(area.left() + selection.x() * sx, area.top() + selection.y() * sy, selection.width() * sx,
                 selection.height() * sy);
        p.save();
        p.setClipRegion(QRegion(area.toAlignedRect()).subtracted(QRegion(r.toAlignedRect())));
        auto shade = palette().shadow().color();
        shade.setAlphaF(.55f);
        p.fillRect(area, shade);
        p.restore();
        p.setPen(QPen(palette().highlight(), 2));
        p.drawRect(r.adjusted(1, 1, -1, -1));
    }
    void mousePressEvent(QMouseEvent *e) override {
        if (e->button() != Qt::LeftButton || !area.contains(e->position()))
            return;
        dragging = true;
        first = pixel(e->position());
    }
    void mouseMoveEvent(QMouseEvent *e) override {
        if (dragging) {
            selection = QRect(first, pixel(e->position())).normalized();
            update();
        }
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (!dragging || e->button() != Qt::LeftButton)
            return;
        dragging = false;
        auto last = pixel(e->position());
        if (first != last)
            selected(QRect(first, last).normalized());
        update();
    }
};
} // namespace
struct DetectorImagePage::Impl {
    acq::AcquisitionRuntime *rt;
    acq::DetectorImageSource source;
    acq::DetectorImageProfile draft;
    QComboBox *size = new QComboBox, *rotation = new QComboBox;
    QCheckBox *horizontal = new QCheckBox(trImage("Flip horizontally")),
              *vertical = new QCheckBox(trImage("Flip vertically")),
              *enabled = new QCheckBox(trImage("Enable ROI"));
    QSpinBox *boxes[4] = {new QSpinBox, new QSpinBox, new QSpinBox, new QSpinBox};
    QLabel *keyLabel = new QLabel;
    QLabel *output = new QLabel;
    QLabel *invalidLabel = nullptr;
    RoiView *view = new RoiView;
    QImage original;
    bool editing = false, dirty = false;
    acq::DetectorImageProfile::Size key() const {
        const auto s = size->currentData().toSize();
        return {s.width(), s.height()};
    }
    void sync(bool rebuild) {
        editing = true;
        const auto [w, h] = key();
        const auto m = draft.resolve(w, h);
        rotation->setCurrentIndex(draft.turns);
        horizontal->setChecked(draft.flipX);
        vertical->setChecked(draft.flipY);
        enabled->setChecked(draft.regions.contains(key()));
        view->full = {m.fullW(), m.fullH()};
        view->selection = enabled->isChecked() ? QRect(m.x, m.y, m.w, m.h) : QRect();
        int max[] = {m.fullW() - 1, m.fullH() - 1, m.fullW() - m.x, m.fullH() - m.y};
        int val[] = {m.x, m.y, m.w, m.h};
        for (int i = 0; i < 4; ++i) {
            boxes[i]->setRange(i < 2 ? 0 : 1, max[i]);
            boxes[i]->setValue(val[i]);
            boxes[i]->setEnabled(enabled->isChecked());
        }
        if (rebuild) {
            view->image = QImage();
            if (w == source.width && h == source.height && !original.isNull()) {
                view->image = original.transformed(QTransform().rotate(90 * m.turns));
                if (m.flipX)
                    view->image.flip(Qt::Horizontal);
                if (m.flipY)
                    view->image.flip(Qt::Vertical);
            }
        }
        output->setText(trImage("Output  %1 × %2 px").arg(m.w).arg(m.h));
        view->update();
        editing = false;
    }
    void change() {
        if (editing)
            return;
        dirty = true;
        draft.turns = rotation->currentIndex();
        draft.flipX = horizontal->isChecked();
        draft.flipY = vertical->isChecked();
        // N8: Keep every stored ROI strictly inside the post-rotation/flip dimensions.
        for (auto &[sz, r] : draft.regions) {
            const auto resolved = draft.resolve(sz.first, sz.second);
            r = {resolved.x, resolved.y, resolved.w, resolved.h};
        }
        sync(true);
    }
};

DetectorImagePage::DetectorImagePage(acq::AcquisitionRuntime *rt) : d(new Impl) {
    setObjectName("DetectorImagePage");
    d->rt = rt;
    if (rt)
        d->source = rt->d4343().imageSource();
    auto &s = d->source;
    d->draft = s.profile;
    auto *outer = new QVBoxLayout(this);
    ui::bindStandardLayout(outer, false);
    auto *row = new QHBoxLayout;
    ui::bindStandardLayout(row, false);
    d->keyLabel->setText(QString::fromStdString(s.key.empty() ? "D4343" : s.key));
    row->addWidget(d->keyLabel);
    row->addStretch();
    row->addWidget(d->size);
    outer->addLayout(row);
    auto add = [&](int w, int h) {
        if (w > 0 && h > 0 && d->size->findData(QSize(w, h)) < 0)
            d->size->addItem(QString("%1 × %2").arg(w).arg(h), QSize(w, h));
    };
    add(s.width, s.height);
    if (rt) {
        auto snap = rt->d4343().snapshot();
        for (auto &m : snap.capabilities.modes)
            if (m.modeId == snap.selectedModeId)
                add(m.width, m.height);
        for (auto &m : snap.capabilities.modes)
            add(m.width, m.height);
    }
    for (auto &[k, r] : s.profile.regions)
        add(k.first, k.second);
    for (int n : {3072, 1536, 1024, 2048, 4096})
        add(n, n);
    if (s.pixels && s.width > 0 && s.height > 0 && s.pixels->size() == size_t(s.width) * s.height) {
        QImage img(s.width, s.height, QImage::Format_Grayscale8);
        auto [lo, hi] = std::minmax_element(s.pixels->begin(), s.pixels->end());
        const int span = std::max(1, *hi - *lo);
        if (!img.isNull())
            for (int y = 0; y < s.height; ++y) {
                auto *line = img.scanLine(y);
                for (int x = 0; x < s.width; ++x)
                    line[x] = uchar(((*s.pixels)[size_t(y) * s.width + x] - *lo) * 255 / span);
            }
        d->original = img;
    }
    s.pixels.reset();
    auto *body = new QHBoxLayout;
    ui::bindStandardLayout(body, false);
    outer->addLayout(body, 1);
    d->view->setMinimumSize(fontMetrics().height() * 12, fontMetrics().height() * 12);
    d->view->setCursor(Qt::CrossCursor);
    d->view->setObjectName("DetectorRoiView");
    body->addWidget(d->view, 1);
    auto *form = new QFormLayout;
    body->addLayout(form);
    d->rotation->setObjectName("DetectorRotation");
    d->rotation->addItems({"0°", trImage("90° clockwise"), "180°", trImage("90° counterclockwise")});
    form->addRow(trImage("Rotation"), d->rotation);
    form->addRow(d->horizontal);
    form->addRow(d->vertical);
    form->addRow(d->enabled);
    d->enabled->setObjectName("DetectorRoiEnabled");
    d->horizontal->setObjectName("DetectorFlipX");
    d->vertical->setObjectName("DetectorFlipY");
    QString names[] = {"X", "Y", trImage("Width"), trImage("Height")};
    for (int i = 0; i < 4; ++i) {
        auto *b = d->boxes[i];
        b->setObjectName(QString("DetectorRoi%1").arg(i));
        b->setKeyboardTracking(false);
        form->addRow(names[i], b);
        connect(b, &QSpinBox::valueChanged, this, [this] {
            if (d->editing)
                return;
            auto &b = d->boxes;
            d->draft.regions[d->key()] = {b[0]->value(), b[1]->value(), b[2]->value(), b[3]->value()};
            d->dirty = true;
            d->sync(false);
        });
    }
    auto *full = new QPushButton(trImage("Full frame"));
    full->setAutoDefault(false);
    form->addRow(full);
    form->addRow(d->output);
    connect(full, &QPushButton::clicked, this, [this] { d->enabled->setChecked(false); });
    connect(d->enabled, &QCheckBox::toggled, this, [this](bool checked) {
        if (d->editing)
            return;
        if (checked)
            d->draft.regions[d->key()] = {0, 0, d->view->full.width(), d->view->full.height()};
        else
            d->draft.regions.erase(d->key());
        d->dirty = true;
        d->sync(false);
    });
    d->view->selected = [this](QRect r) {
        d->draft.regions[d->key()] = {r.x(), r.y(), r.width(), r.height()};
        d->dirty = true;
        d->sync(false);
    };
    connect(d->rotation, &QComboBox::currentIndexChanged, this, [this] { d->change(); });
    for (auto *b : {d->horizontal, d->vertical})
        connect(b, &QCheckBox::toggled, this, [this] { d->change(); });
    connect(d->size, &QComboBox::currentIndexChanged, this, [this] { d->sync(true); });
    d->invalidLabel = new QLabel(trImage("Invalid profile. Reset and apply to replace it."));
    d->invalidLabel->setObjectName("DetectorImageInvalidLabel");
    d->invalidLabel->setVisible(!s.loaded);
    outer->addWidget(d->invalidLabel);
    d->sync(true);
    const bool canEdit =
        rt && !s.key.empty() && !rt->devices().isSessionLocked() &&
        rt->devices().currentRole() != acq::UserRole::Operator;
    setEnabled(canEdit);
}
DetectorImagePage::~DetectorImagePage() = default;
void DetectorImagePage::refreshFromRuntime() {
    if (!d->rt) return;
    const auto latest = d->rt->d4343().imageSource();
    if (latest.key != d->source.key) {
        d->source = latest;
        d->source.pixels.reset();
        d->draft = latest.profile;
        d->dirty = false;
        d->keyLabel->setText(QString::fromStdString(latest.key.empty() ? "D4343" : latest.key));
        if (d->invalidLabel) d->invalidLabel->setVisible(!latest.loaded);
        d->sync(true);
    }
    const bool canEdit =
        !d->source.key.empty() && !d->rt->devices().isSessionLocked() &&
        d->rt->devices().currentRole() != acq::UserRole::Operator;
    setEnabled(canEdit);
}
void DetectorImagePage::reset() {
    d->draft = {};
    d->dirty = true;
    d->sync(true);
}
bool DetectorImagePage::apply() {
    if (!d->dirty)
        return true;
    if (!d->rt)
        return false;
    // N8: Detect detector identity change while SettingsDialog was open.
    const auto latest = d->rt->d4343().imageSource();
    if (latest.key != d->source.key) {
        refreshFromRuntime();
        const QString msg = trImage("Detector identity changed; settings were reloaded for the active detector. Please review and apply again.");
        if (d->invalidLabel) {
            d->invalidLabel->setText(msg);
            d->invalidLabel->setVisible(true);
        }
        if (isVisible()) {
            QMessageBox::warning(this, trImage("Detector image"), msg);
        }
        return false;
    }
    const auto state = d->rt->devices().systemState();
    if ((state != acq::SystemState::Idle && state != acq::SystemState::Unconfigured) ||
        d->rt->acquisition().isRunningOrPaused() || d->rt->d4343().snapshot().calibrating) {
        const QString msg = trImage("Stop the current task before applying image settings.");
        if (d->invalidLabel) {
            d->invalidLabel->setText(msg);
            d->invalidLabel->setVisible(true);
        }
        if (isVisible()) {
            QMessageBox::warning(this, trImage("Detector image"), msg);
        }
        return false;
    }
    // N6: Route through DeviceManager so role/lock checks and audit logging are strictly enforced.
    const auto saveRes = d->rt->devices().saveDetectorImageProfile(d->source.key, d->draft);
    if (!saveRes.ok()) {
        const QString msg = QString::fromUtf8(saveRes.error.message.c_str());
        if (d->invalidLabel) {
            d->invalidLabel->setText(msg);
            d->invalidLabel->setVisible(true);
        }
        if (isVisible()) {
            QMessageBox::warning(this, trImage("Detector image"), msg);
        }
        return false;
    }
    d->source.loaded = true;
    if (d->invalidLabel) {
        d->invalidLabel->setVisible(false);
    }
    d->dirty = false;
    return true;
}
} // namespace ct
