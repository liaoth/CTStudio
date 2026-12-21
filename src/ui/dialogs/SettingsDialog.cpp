#include "modules/ModuleHelpers.h"
#include "ui/dialogs/SettingsDialog.h"
#include "DetectorImagePage.h"

#include "AppSettings.h"
#include "acquisition/CaptureOutput.h"
#include "acquisition/ImageSaveService.h"
#include <QStorageInfo>
#include "ui/components/UiPrimitives.h"
#include "ui/dialogs/LoginDialog.h"
#include "ui/dialogs/UserManualDialog.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "i18n/TranslatorLoader.h"
#include "plugins/PluginManager.h"
#include "ui/theme/ThemeManager.h"
#include "acquisition/AcquisitionRuntime.h"
#include "diagnostics/CrashHandler.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QCheckBox>
#include <QColorDialog>
#include <QComboBox>
#include <QTimer>
#include <QCompleter>
#include <QMetaProperty>
#include <QScrollBar>
#include "processing/ImageFilterFramework.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPointer>
#include <QPushButton>
#include <QScreen>
#include <atomic>
#include <memory>
#include <thread>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTextStream>
#include <QUrl>
#include <QVBoxLayout>

namespace ct {
namespace {

QLabel *note(const QString &text, QWidget *parent) {
    auto *label = new QLabel(text, parent);
    label->setObjectName(QStringLiteral("PanelNote"));
    label->setWordWrap(true);
    return label;
}

class CardBuilder final {
public:
    CardBuilder(QVBoxLayout *page, const QString &title, QWidget *parent) {
        auto *card = new QFrame(parent);
        card->setObjectName(QStringLiteral("SettingsCard"));
        layout_ = new QVBoxLayout(card);
        ui::bindStandardLayout(layout_);
        layout_->setSpacing(0);
        if (!title.isEmpty()) {
            auto *caption = new QLabel(title, card);
            caption->setObjectName(QStringLiteral("SettingsCardTitle"));
            layout_->addWidget(caption);
            layout_->addSpacing(8);
        }
        page->addWidget(card);
        card_ = card;
    }

    void addRow(const QString &title, const QString &desc, QWidget *control) {
        addDividerIfNeeded();
        auto *rowWidget = new QWidget(card_);
        auto *row = new QHBoxLayout(rowWidget);
        row->setContentsMargins(0, 10, 0, 10);
        row->setSpacing(16);
        auto *left = new QVBoxLayout;
        left->setContentsMargins(0, 0, 0, 0);
        left->setSpacing(2);
        auto *t = new QLabel(title, rowWidget);
        t->setWordWrap(true);
        t->setObjectName(QStringLiteral("SettingsRowTitle"));
        left->addWidget(t);
        if (!desc.isEmpty()) {
            auto *d = new QLabel(desc, rowWidget);
            d->setObjectName(QStringLiteral("SettingsRowDesc"));
            d->setWordWrap(true);
            left->addWidget(d);
        }
        row->addLayout(left, 1);
        if (control) {
            row->addWidget(control, 0, Qt::AlignVCenter);
        }
        layout_->addWidget(rowWidget);
    }

    void addFullWidthRow(const QString &title, const QString &desc, QWidget *widget) {
        addDividerIfNeeded();
        auto *block = new QWidget(card_);
        auto *col = new QVBoxLayout(block);
        col->setContentsMargins(0, 10, 0, 10);
        col->setSpacing(6);
        if (!title.isEmpty()) {
            auto *t = new QLabel(title, block);
            t->setWordWrap(true);
        t->setObjectName(QStringLiteral("SettingsRowTitle"));
            col->addWidget(t);
        }
        if (!desc.isEmpty()) {
            auto *d = new QLabel(desc, block);
            d->setObjectName(QStringLiteral("SettingsRowDesc"));
            d->setWordWrap(true);
            col->addWidget(d);
        }
        if (widget) col->addWidget(widget);
        layout_->addWidget(block);
    }

private:
    void addDividerIfNeeded() {
        if (rowCount_++ > 0) {
            auto *line = new QFrame(card_);
            line->setObjectName(QStringLiteral("PanelRowDivider"));
            layout_->addWidget(line);
        }
    }

    QFrame *card_ = nullptr;
    QVBoxLayout *layout_ = nullptr;
    int rowCount_ = 0;
};

QWidget *directoryField(QWidget *parent, QLineEdit **edit, const QString &title) {
    auto *row = new QWidget(parent);
    auto *layout = new QHBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(8);
    *edit = new QLineEdit(row);
    (*edit)->setPlaceholderText(QCoreApplication::translate("CtStudio", "Leave blank to use the last location"));
    auto *browse = new QPushButton(QCoreApplication::translate("CtStudio", "Browse..."), row);
    browse->setProperty("variant", QStringLiteral("secondary"));
    layout->addWidget(*edit, 1);
    layout->addWidget(browse);
    QObject::connect(browse, &QPushButton::clicked, row, [parent, edit, title]() {
        const QString path = QFileDialog::getExistingDirectory(
            parent, title, (*edit)->text(), QFileDialog::ShowDirsOnly);
        if (!path.isEmpty()) (*edit)->setText(path);
    });
    return row;
}

} // namespace

SettingsDialog::SettingsDialog(QWidget *parent, acq::AcquisitionRuntime *runtime,
                               workbench::CommandRegistry *commands)
    : QDialog(parent), runtime_(runtime), commands_(commands) {
    auto &settings = AppSettings::instance();
    originalThemeMode_ = static_cast<int>(settings.themeMode());
    originalFontScale_ = settings.fontScale();
    originalDensity_ = settings.interfaceDensity();
    originalContrast_ = settings.highContrast();
    setWindowTitle(QCoreApplication::translate("CtStudio", "CTStudio Settings"));
    setMinimumSize(760, 500);
    buildUi();
    loadFromSettings();
    loadAcquisitionDefaults();
    const QRect available = screen() ? screen()->availableGeometry()
                                     : QGuiApplication::primaryScreen()->availableGeometry();
    resize(qMin(1000, available.width() - 40), qMin(720, available.height() - 40));
}

void SettingsDialog::buildUi() {
    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    auto *body = new QWidget(this);
    auto *bodyLayout = new QHBoxLayout(body);
    bodyLayout->setContentsMargins(0, 0, 0, 0);
    bodyLayout->setSpacing(0);

    auto *sidebar = new QWidget(body);
    sidebar->setObjectName(QStringLiteral("SettingsSidebar"));
    const auto updateSidebar = [sidebar]() {
        const QString longest = QCoreApplication::translate("CtStudio", "Appearance & Accessibility");
        sidebar->setFixedWidth(qMax(208, sidebar->fontMetrics().horizontalAdvance(longest) + 80));
    };
    updateSidebar();
    connect(&theme::Events::instance(), &theme::Events::changed, sidebar, updateSidebar);
    auto *sideLayout = new QVBoxLayout(sidebar);
    sideLayout->setContentsMargins(0, 18, 0, 12);
    sideLayout->setSpacing(10);

    auto *brandBox = new QWidget(sidebar);
    auto *brandLayout = new QVBoxLayout(brandBox);
    brandLayout->setContentsMargins(18, 0, 14, 6);
    brandLayout->setSpacing(2);
    auto *brandTitle = new QLabel(QCoreApplication::translate("CtStudio", "Application Settings"), brandBox);
    brandTitle->setObjectName(QStringLiteral("SettingsBrandTitle"));
    auto *brandSub = new QLabel(QCoreApplication::translate("CtStudio", "CTStudio Workstation Configuration"), brandBox);
    brandSub->setWordWrap(true);
    brandSub->setObjectName(QStringLiteral("SettingsBrandSubtitle"));
    brandLayout->addWidget(brandTitle);
    brandLayout->addWidget(brandSub);
    sideLayout->addWidget(brandBox);

    auto *search = new QLineEdit(sidebar);
    search->setObjectName(QStringLiteral("SettingsSearch"));
    search->setPlaceholderText(QCoreApplication::translate("CtStudio", "Search settings"));
    search->setClearButtonEnabled(true);
    brandLayout->addWidget(search);
    auto *nav = new QListWidget(sidebar);
    nav_ = nav;
    nav->setObjectName(QStringLiteral("SettingsNav"));
    nav->setIconSize(QSize(18, 18));
    nav->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sideLayout->addWidget(nav, 1);
    bodyLayout->addWidget(sidebar);

    auto *stack = new QStackedWidget(body);
    stack->setObjectName(QStringLiteral("SettingsStack"));
    bodyLayout->addWidget(stack, 1);
    root->addWidget(body, 1);

    auto addPage = [nav, stack](const QString &name, const QString &subtitle,
                                const QString &iconName) {
        auto *item = new QListWidgetItem(
            IconManager::instance().icon(iconName, 18), name);
        nav->addItem(item);

        auto *scroll = new QScrollArea(stack);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto *page = new QWidget(scroll);
        auto *layout = new QVBoxLayout(page);
        ui::bindStandardLayout(layout);

        auto *header = new QWidget(page);
        auto *hLayout = new QVBoxLayout(header);
        hLayout->setContentsMargins(0, 0, 0, 4);
        hLayout->setSpacing(3);
        auto *titleLabel = new QLabel(name, header);
        titleLabel->setObjectName(QStringLiteral("SettingsPageTitle"));
        auto *subLabel = new QLabel(subtitle, header);
        subLabel->setObjectName(QStringLiteral("SettingsPageSubtitle"));
        hLayout->addWidget(titleLabel);
        subLabel->setWordWrap(true);
        hLayout->addWidget(subLabel);
        layout->addWidget(header);

        scroll->setWidget(page);
        stack->addWidget(scroll);
        return layout;
    };

    connect(nav, &QListWidget::currentRowChanged, stack,
            &QStackedWidget::setCurrentIndex);

    connect(nav, &QListWidget::currentRowChanged, this, [this](int row) {
        sectionAnchor_ = nullptr;
        if (row != shortcutsPageIndex_ && !shortcutCategory_.isEmpty()) {
            shortcutCategory_.clear();
            populateShortcutsTable(shortcutSearchEdit_->text());
        }
    });
    // 1. Appearance & Accessibility
    auto *appearance = addPage(
        QCoreApplication::translate("CtStudio", "Appearance & Accessibility"),
        QCoreApplication::translate("CtStudio", "Adjust theme palette, UI font scale, density, language and accessibility options; theme changes preview immediately."),
        QStringLiteral("color"));
    CardBuilder displayCard(appearance, QCoreApplication::translate("CtStudio", "Theme & Typography"), this);
    themeCombo_ = new QComboBox(this);
    themeCombo_->setObjectName(QStringLiteral("SettingsTheme"));
    themeCombo_->setFixedWidth(200);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "Follow System"), 0);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "VS 2026 Light"), 1);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "VS 2026 Dark"), 2);
    themeCombo_->addItem(QCoreApplication::translate("CtStudio", "VS 2026 Cool Breeze"), 3);
    displayCard.addRow(QCoreApplication::translate("CtStudio", "Color Theme"),
                       QCoreApplication::translate("CtStudio", "Visual Studio 2026 Fluent UI Dark, Light, or Cool Breeze engineering theme"), themeCombo_);

    fontScaleCombo_ = new QComboBox(this);
    fontScaleCombo_->setObjectName(QStringLiteral("SettingsFontScale"));
    fontScaleCombo_->setFixedWidth(200);
    for (int percent : {100, 110, 125, 150})
        fontScaleCombo_->addItem(QStringLiteral("%1%").arg(percent), percent);
    displayCard.addRow(QCoreApplication::translate("CtStudio", "Interface Scale"),
                       QCoreApplication::translate("CtStudio", "Proportionally scale interface text, title bar, and status bar metrics"), fontScaleCombo_);

    densityCombo_ = new QComboBox(this);
    densityCombo_->setObjectName(QStringLiteral("SettingsDensity"));
    densityCombo_->setFixedWidth(200);
    densityCombo_->addItem(QCoreApplication::translate("CtStudio", "Compact"), 0);
    densityCombo_->addItem(QCoreApplication::translate("CtStudio", "Balanced"), 1);
    densityCombo_->addItem(QCoreApplication::translate("CtStudio", "Comfortable"), 2);
    displayCard.addRow(QCoreApplication::translate("CtStudio", "Interface Density"),
                       QCoreApplication::translate("CtStudio", "Control vertical spacing of buttons, tables, and tab strips"), densityCombo_);

    languageCombo_ = new QComboBox(this);
    languageCombo_->setObjectName(QStringLiteral("SettingsLanguageCombo"));
    languageCombo_->setFixedWidth(200);
    languageCombo_->addItem(QStringLiteral("中文 (简体)"), QStringLiteral("zh_CN"));
    languageCombo_->addItem(QStringLiteral("English (US)"), QStringLiteral("en_US"));
    displayCard.addRow(QCoreApplication::translate("CtStudio", "Display Language"),
                       QCoreApplication::translate("CtStudio", "Select interface language (zh_CN / en_US)"), languageCombo_);

    languageRestartHint_ = note(
        QCoreApplication::translate("CtStudio", "Language changes apply on next startup of CTStudio."), this);
    languageRestartHint_->setObjectName(QStringLiteral("SettingsLanguageHint"));
    languageRestartHint_->setProperty("semanticRole", QStringLiteral("warning"));
    languageRestartHint_->setVisible(false);
    displayCard.addFullWidthRow(QString(), QString(), languageRestartHint_);

    contrastCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable High Contrast"), this);
    contrastCheck_->setObjectName(QStringLiteral("SettingsContrast"));
    displayCard.addRow(QCoreApplication::translate("CtStudio", "High Contrast Mode"),
                       QCoreApplication::translate("CtStudio", "Enhance text and control boundary contrast for low-light or accessibility needs"),
                       contrastCheck_);

    reducedMotionCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Reduce motion animations"), this);
    reducedMotionCheck_->setObjectName(QStringLiteral("SettingsReducedMotion"));
    displayCard.addRow(QCoreApplication::translate("CtStudio", "Reduced Motion"),
                       QCoreApplication::translate("CtStudio", "Disable 80-120 ms smooth hover and banner transitions for instant feedback"),
                       reducedMotionCheck_);
    appearance->addStretch();

    connect(themeCombo_, &QComboBox::currentIndexChanged, this,
            [this]() { applyPreview(); });
    connect(fontScaleCombo_, &QComboBox::currentIndexChanged, this,
            [this]() { applyPreview(); });
    connect(densityCombo_, &QComboBox::currentIndexChanged, this,
            [this]() { applyPreview(); });
    connect(contrastCheck_, &QCheckBox::toggled, this,
            [this]() { applyPreview(); });
    connect(languageCombo_, &QComboBox::currentIndexChanged, this, [this]() {
        if (languageRestartHint_) {
            const QString chosen = languageCombo_->currentData().toString();
            languageRestartHint_->setVisible(chosen != i18n::activeLocale());
        }
    });

    // 2. 工作区
    auto *workspace = addPage(
        QCoreApplication::translate("CtStudio", "Workspace"),
        QCoreApplication::translate("CtStudio", "Manage multi-image layout persistence and accidental-close confirmations."),
        QStringLiteral("window"));
    CardBuilder startupCard(workspace, QCoreApplication::translate("CtStudio", "Startup and layout"), this);
    restoreLayoutCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    startupCard.addRow(QCoreApplication::translate("CtStudio", "Restore the previous workspace"),
                       QCoreApplication::translate("CtStudio", "Restore dock panels, split views, image sources and view settings on startup."),
                       restoreLayoutCheck_);
    autoSaveLayoutCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    startupCard.addRow(QCoreApplication::translate("CtStudio", "Save layout on exit"),
                       QCoreApplication::translate("CtStudio", "Save the current workspace before closing the main window."),
                       autoSaveLayoutCheck_);
    maximizeCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    startupCard.addRow(QCoreApplication::translate("CtStudio", "Start maximized"),
                       QCoreApplication::translate("CtStudio", "Maximize the main window on startup."),
                       maximizeCheck_);

    CardBuilder confirmCard(workspace, QCoreApplication::translate("CtStudio", "Close and confirmation settings"), this);
    closeActionCombo_ = new QComboBox(this);
    closeActionCombo_->setObjectName(QStringLiteral("CloseAction"));
    using CloseAction = AppSettings::CloseAction;
    closeActionCombo_->addItem(QCoreApplication::translate("CtStudio", "Minimize to tray"), static_cast<int>(CloseAction::Tray));
    closeActionCombo_->addItem(QCoreApplication::translate("CtStudio", "Minimize to taskbar"), static_cast<int>(CloseAction::Taskbar));
    closeActionCombo_->addItem(QCoreApplication::translate("CtStudio", "Exit application"), static_cast<int>(CloseAction::Exit));
    confirmCard.addRow(QCoreApplication::translate("CtStudio", "When clicking Close (×)"),
                       QCoreApplication::translate("CtStudio", "Choose what happens when the main window closes."),
                       closeActionCombo_);
    trayNoticeCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
#ifdef Q_OS_WIN
    auto *traySettings = new QPushButton(QCoreApplication::translate("CtStudio", "Taskbar settings"), this);
    connect(traySettings, &QPushButton::clicked, this, [] {
        QDesktopServices::openUrl(QUrl(QStringLiteral("ms-settings:taskbar")));
    });
    confirmCard.addRow(QCoreApplication::translate("CtStudio", "Tray icon visibility"),
                       QCoreApplication::translate("CtStudio", "To keep CTStudio beside the clock, drag its icon out of the hidden icons menu or enable it in taskbar settings."), traySettings);
#endif
    connect(closeActionCombo_, &QComboBox::currentIndexChanged, this, [this] {
        trayNoticeCheck_->setEnabled(closeActionCombo_->currentData().toInt() == static_cast<int>(CloseAction::Tray));
    });
    confirmCard.addRow(QCoreApplication::translate("CtStudio", "Show tray notification"),
                       QCoreApplication::translate("CtStudio", "Show a notification the first time the window minimizes to the tray."),
                       trayNoticeCheck_);
    confirmMultipleCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    confirmCard.addRow(QCoreApplication::translate("CtStudio", "Confirm closing multiple images"),
                       QCoreApplication::translate("CtStudio", "Ask before closing multiple images at once."),
                       confirmMultipleCheck_);
    confirmExitCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Enable"), this);
    confirmCard.addRow(QCoreApplication::translate("CtStudio", "Confirm exit"),
                       QCoreApplication::translate("CtStudio", "Ask before exiting from the tray or with Ctrl+Q."),
                       confirmExitCheck_);
    workspace->addStretch();

    // 3. 文件与图像
    auto *files = addPage(
        QCoreApplication::translate("CtStudio", "Files & Images"),
        QCoreApplication::translate("CtStudio", "Configure default image paths, initial viewer scaling, and export formats."),
        QStringLiteral("image"));
    CardBuilder dirCard(files, QCoreApplication::translate("CtStudio", "Default directories"), this);
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Open images from"),
        QCoreApplication::translate("CtStudio", "Initial folder for the image picker"),
        directoryField(this, &imageDirectoryEdit_, QCoreApplication::translate("CtStudio", "Select image directory")));
    imageDirectoryEdit_->setObjectName(QStringLiteral("SettingsOpenDirectory"));
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Export images to"),
        QCoreApplication::translate("CtStudio", "Default folder for Save As"),
        directoryField(this, &exportDirectoryEdit_, QCoreApplication::translate("CtStudio", "Select export directory")));
    exportDirectoryEdit_->setObjectName(QStringLiteral("SettingsExportDirectory"));

    dirCard.addFullWidthRow(QCoreApplication::translate("CtStudio","Acquisition folder"),
        QCoreApplication::translate("CtStudio","Year / DR or CT / Run"),
        directoryField(this,&captureDirectory_,QCoreApplication::translate("CtStudio","Acquisition folder")));
    captureDirectory_->setObjectName("SettingsCaptureDirectory");
    auto *formats = new QWidget(this);
    auto *formatRow = new QHBoxLayout(formats);
    formatRow->setContentsMargins(0,0,0,0);
    captureDr_=new QComboBox(formats);
    captureCt_=new QComboBox(formats);
    for(auto *box : {captureDr_,captureCt_}) {
        box->addItem("TIFF 16-bit","tif");
        box->addItem("RAW 16-bit LE","raw");
    }
    captureDr_->addItem("PNG 16-bit","png");
    captureDr_->addItem("DICOM 16-bit","dcm");
    captureDr_->addItem("BMP 8-bit","bmp");
    captureDr_->addItem("JPEG 8-bit","jpg");
    formatRow->addWidget(new QLabel("DR",formats));
    formatRow->addWidget(captureDr_,1);
    formatRow->addWidget(new QLabel("CT",formats));
    formatRow->addWidget(captureCt_,1);
    auto *space = new QLabel(formats);
    formatRow->addWidget(space);
    auto *spaceTimer = new QTimer(this);
    spaceTimer->setSingleShot(true);
    spaceTimer->setInterval(200);
    auto spaceSeq = std::make_shared<std::atomic<quint64>>(0);
    QPointer<QLabel> spaceGuard(space);
    connect(spaceTimer, &QTimer::timeout, this, [this, spaceGuard, spaceSeq]() {
        if (!spaceGuard || !captureDirectory_) return;
        const QString path = captureDirectory_->text().trimmed();
        if (path.isEmpty()) {
            spaceGuard->clear();
            return;
        }
        const quint64 seq = spaceSeq->fetch_add(1, std::memory_order_acq_rel) + 1;
        std::thread([path, spaceGuard, spaceSeq, seq]() {
            QDir dir(path);
            while (!dir.exists() && dir.cdUp()) {}
            const qint64 n = QStorageInfo(dir).bytesAvailable();
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [spaceGuard, spaceSeq, seq, n]() {
                        if (!spaceGuard || spaceSeq->load(std::memory_order_acquire) != seq) return;
                        spaceGuard->setText(
                            n > 0 ? QCoreApplication::translate("CtStudio", "%1 GB free").arg(n / 1073741824., 0, 'f', 1)
                                  : QString());
                    },
                    Qt::QueuedConnection);
            }
        }).detach();
    });
    connect(captureDirectory_, &QLineEdit::textChanged, this, [spaceTimer](const QString &) {
        spaceTimer->start();
    });
    dirCard.addFullWidthRow(QCoreApplication::translate("CtStudio", "Acquisition formats"), QString(), formats);
    captureCache_ = new QSpinBox(this);
    captureCache_->setObjectName("SettingsCaptureCache");
    captureCache_->setRange(1, 192);
    captureCache_->setSuffix(" GiB");
    dirCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Image save cache"),
        QCoreApplication::translate("CtStudio", "Allocated on demand with dynamic system memory reserve (1-16 GiB)"),
        captureCache_);
    CardBuilder raw(files, QCoreApplication::translate("CtStudio", "RAW import"), this);
    const auto rawNumber = [&](const QString &label, int low, int high) {
        auto *spin = new QSpinBox(this);
        spin->setRange(low, high);
        raw.addRow(label, {}, spin);
        return spin;
    };
    rawWidth_ = rawNumber(QCoreApplication::translate("CtStudio", "Width"), 1, 32768);
    rawWidth_->setObjectName(QStringLiteral("RawDefaultWidth"));
    rawHeight_ = rawNumber(QCoreApplication::translate("CtStudio", "Height"), 1, 32768);
    rawHeader_ = rawNumber(QCoreApplication::translate("CtStudio", "Header bytes"), 0, 16777216);
    rawType_ = new QComboBox(this);
    rawType_->addItems({QStringLiteral("UInt8"), QStringLiteral("UInt16"), QStringLiteral("Int16"),
                        QStringLiteral("Float32"), "Int8", "UInt24", "Int24", "UInt32", "Int32"});
    raw.addRow(QCoreApplication::translate("CtStudio", "Pixel type"), {}, rawType_);
    rawEndian_ = new QCheckBox(this);
    raw.addRow(QCoreApplication::translate("CtStudio", "Big endian"), {}, rawEndian_);
    CardBuilder imgCard(files, QCoreApplication::translate("CtStudio", "Viewer and export defaults"), this);
    fitNewImageCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Fit to window"), this);
    imgCard.addRow(QCoreApplication::translate("CtStudio", "Initial image zoom"),
                   QCoreApplication::translate("CtStudio", "Fit new images to the window or show them at 1:1."),
                   fitNewImageCheck_);
    exportFormatCombo_ = new QComboBox(this);
    exportFormatCombo_->setFixedWidth(200);
    exportFormatCombo_->addItem(QCoreApplication::translate("CtStudio", "Lossless TIFF (*.tif)"), QStringLiteral("tiff"));
    exportFormatCombo_->addItem(QStringLiteral("PNG (*.png)"), QStringLiteral("png"));
    exportFormatCombo_->addItem(QStringLiteral("BMP (*.bmp)"), QStringLiteral("bmp"));
    exportFormatCombo_->addItem(QStringLiteral("JPEG (*.jpg)"), QStringLiteral("jpeg"));
    imgCard.addRow(QCoreApplication::translate("CtStudio", "Default export format"),
                   QCoreApplication::translate("CtStudio", "TIFF and PNG preserve 16-bit data. BMP and JPEG use 8-bit mapping."),
                   exportFormatCombo_);
    exportContentCombo_ = new QComboBox(this);
    exportContentCombo_->setFixedWidth(200);
    exportContentCombo_->addItem(QCoreApplication::translate("CtStudio", "Original pixels"), 0);
    exportContentCombo_->addItem(QCoreApplication::translate("CtStudio", "Displayed image"), 1);
    imgCard.addRow(QCoreApplication::translate("CtStudio", "Default export content"),
                   QCoreApplication::translate("CtStudio", "Save original intensities or the displayed windowing and inversion."),
                   exportContentCombo_);
    pixelProbeCheck_ = new QCheckBox(QCoreApplication::translate("CtStudio", "Show"), this);
    imgCard.addRow(QCoreApplication::translate("CtStudio", "Pixel probe in the image status bar"),
                   QCoreApplication::translate("CtStudio", "Show coordinates, original intensity and display value on hover."),
                   pixelProbeCheck_);
    files->addStretch();

    auto makeColorPicker = [this](const QString &title) {
        auto *btn = new ui::ColorSwatchButton(this);
        connect(btn, &QPushButton::clicked, this, [this, btn, title]() {
            const QColor cur(btn->property("colorHex").toString());
            const QColor picked = QColorDialog::getColor(cur.isValid() ? cur : Qt::cyan, this, title);
            if (picked.isValid()) setColorButtonHex(btn, picked.name());
        });
        return btn;
    };

    // 4. Image Processing
    auto *processing = addPage(
        QCoreApplication::translate("CtStudio", "Image Processing"),
        QCoreApplication::translate("CtStudio", "Configure defaults for enhancement, calibration, W/L mapping, FFT filtering, and multi-image fusion."),
        QStringLiteral("wand"));
    CardBuilder enhanceCard(processing, QStringLiteral("增强与显示映射"), this);
    procApplyRawCheck_ = new QCheckBox(QStringLiteral("基于原始像素执行"), this);
    enhanceCard.addRow(QStringLiteral("默认滤波作用基准"),
                       QStringLiteral("勾选时算法默认在原始未修改像素上执行，取消则在当前结果上叠加"),
                       procApplyRawCheck_);
    procAutoWlLowSpin_ = new QDoubleSpinBox(this);
    procAutoWlLowSpin_->setRange(0.0, 20.0);
    procAutoWlLowSpin_->setDecimals(2);
    procAutoWlLowSpin_->setSingleStep(0.1);
    procAutoWlLowSpin_->setSuffix(QStringLiteral(" %"));
    procAutoWlLowSpin_->setFixedWidth(130);
    enhanceCard.addRow(QStringLiteral("自动窗宽下限裁剪"),
                       QStringLiteral("自动拉伸窗宽窗位时忽略最暗像素的百分位比例"),
                       procAutoWlLowSpin_);
    procAutoWlHighSpin_ = new QDoubleSpinBox(this);
    procAutoWlHighSpin_->setRange(80.0, 100.0);
    procAutoWlHighSpin_->setDecimals(2);
    procAutoWlHighSpin_->setSingleStep(0.1);
    procAutoWlHighSpin_->setSuffix(QStringLiteral(" %"));
    procAutoWlHighSpin_->setFixedWidth(130);
    enhanceCard.addRow(QStringLiteral("自动窗宽上限裁剪"),
                       QStringLiteral("自动拉伸窗宽窗位时忽略最亮坏点极值的百分位比例"),
                       procAutoWlHighSpin_);
    procDefaultGammaSpin_ = new QDoubleSpinBox(this);
    procDefaultGammaSpin_->setRange(0.1, 5.0);
    procDefaultGammaSpin_->setDecimals(2);
    procDefaultGammaSpin_->setSingleStep(0.1);
    procDefaultGammaSpin_->setFixedWidth(130);
    enhanceCard.addRow(QStringLiteral("默认 Gamma 值"),
                       QStringLiteral("打开图像或重置显示映射时的初始 Gamma 曲线"),
                       procDefaultGammaSpin_);
    procHistBinsCombo_ = new QComboBox(this);
    procHistBinsCombo_->setFixedWidth(130);
    procHistBinsCombo_->addItem(QStringLiteral("128 柱"), 128);
    procHistBinsCombo_->addItem(QStringLiteral("256 柱"), 256);
    procHistBinsCombo_->addItem(QStringLiteral("512 柱"), 512);
    enhanceCard.addRow(QStringLiteral("直方图分箱精度"),
                       QStringLiteral("窗宽映射面板中灰度分布直方图的统计分箱数"),
                       procHistBinsCombo_);
    procLivePreviewCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    enhanceCard.addRow(QStringLiteral("算法参数实时预览"),
                       QStringLiteral("调节滤波/增强参数后自动提示并支持快速预览"),
                       procLivePreviewCheck_);

    CardBuilder advCard(processing, QStringLiteral("校准、频域与多图融合"), this);
    advCard.addFullWidthRow(QCoreApplication::translate("CtStudio", "Calibration files"), {},
        directoryField(this, &calibrationDirectory_, QCoreApplication::translate("CtStudio", "Calibration files")));
    averageMode_ = new QComboBox(this);
    averageMode_->addItems({QCoreApplication::translate("CtStudio", "Mean"),
                            QCoreApplication::translate("CtStudio", "Median"),
                            QCoreApplication::translate("CtStudio", "Trimmed mean")});
    advCard.addRow(QCoreApplication::translate("CtStudio", "Frame averaging"), {}, averageMode_);
    procDefectColorBtn_ = makeColorPicker(QStringLiteral("选择坏点高亮颜色"));
    advCard.addRow(QStringLiteral("坏点掩膜高亮颜色"),
                   QStringLiteral("校准面板预览坏点图时在画布上标记坏点的颜色"),
                   procDefectColorBtn_);
    procDefectOpacitySpin_ = new QSpinBox(this);
    procDefectOpacitySpin_->setRange(10, 100);
    procDefectOpacitySpin_->setSuffix(QStringLiteral(" %"));
    procDefectOpacitySpin_->setFixedWidth(130);
    advCard.addRow(QStringLiteral("坏点掩膜透明度"),
                   QStringLiteral("坏点高亮层覆盖在原图上的不透明度"),
                   procDefectOpacitySpin_);
    procFftLogCheck_ = new QCheckBox(QStringLiteral("默认对数显示"), this);
    advCard.addRow(QStringLiteral("FFT 频谱默认尺度"),
                   QStringLiteral("打开 FFT 频域滤波时默认使用对数幅度谱便于观察高频噪声"),
                   procFftLogCheck_);
    procAlignModeCombo_ = new QComboBox(this);
    procAlignModeCombo_->setFixedWidth(180);
    procAlignModeCombo_->addItem(QStringLiteral("平移 (Translation)"), 0);
    procAlignModeCombo_->addItem(QStringLiteral("刚体 (Rigid)"), 1);
    procAlignModeCombo_->addItem(QStringLiteral("仿射 (Affine)"), 2);
    advCard.addRow(QStringLiteral("多图配准默认变换"),
                   QStringLiteral("多图配准与融合工作台的初始几何变换模型"),
                   procAlignModeCombo_);
    processing->addStretch();

    // 5. Metrology & Crosshair
    auto *metrology = addPage(
        QCoreApplication::translate("CtStudio", "Metrology & Crosshair"),
        QCoreApplication::translate("CtStudio", "Customize measurement annotation styling, units, precision, edge detection, and crosshair defaults."),
        QStringLiteral("ruler"));
    CardBuilder metStyleCard(metrology, QStringLiteral("测量标注外观"), this);
    metColorBtn_ = makeColorPicker(QStringLiteral("选择测量线条颜色"));
    metStyleCard.addRow(QStringLiteral("测量线条颜色"), QStringLiteral("常规状态下几何测量图形与标注边框颜色"), metColorBtn_);
    metSelColorBtn_ = makeColorPicker(QStringLiteral("选择选中高亮颜色"));
    metStyleCard.addRow(QStringLiteral("选中高亮颜色"), QStringLiteral("选中某条测量项时的强调高亮颜色"), metSelColorBtn_);
    metTextColorBtn_ = makeColorPicker(QStringLiteral("选择标注文字颜色"));
    metStyleCard.addRow(QStringLiteral("标注文字颜色"), QStringLiteral("画布测量结果胶囊标签内的文字颜色"), metTextColorBtn_);
    metBgColorBtn_ = makeColorPicker(QStringLiteral("选择标注背景颜色"));
    metStyleCard.addRow(QStringLiteral("标注背景颜色"), QStringLiteral("画布测量结果胶囊标签的背景填充色"), metBgColorBtn_);
    metLineWidthSpin_ = new QSpinBox(this);
    metLineWidthSpin_->setRange(1, 8);
    metLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    metLineWidthSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("测量线条粗细"), QStringLiteral("直线、角度、圆/椭圆/矩形/多边形的线条宽度"), metLineWidthSpin_);
    metFontSizeSpin_ = new QSpinBox(this);
    metFontSizeSpin_->setRange(7, 24);
    metFontSizeSpin_->setSuffix(QStringLiteral(" pt"));
    metFontSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("标注字体大小"), QStringLiteral("画布上数值标注标签的显示字号"), metFontSizeSpin_);
    metOpacitySpin_ = new QSpinBox(this);
    metOpacitySpin_->setRange(15, 100);
    metOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("测量整体透明度"), QStringLiteral("控制测量线条与文字的不透明度"), metOpacitySpin_);
    metBgOpacitySpin_ = new QSpinBox(this);
    metBgOpacitySpin_->setRange(0, 100);
    metBgOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metBgOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("标签背景透明度"), QStringLiteral("设为 0% 时标注仅保留边框与文字"), metBgOpacitySpin_);
    metHandleSizeSpin_ = new QSpinBox(this);
    metHandleSizeSpin_->setRange(3, 10);
    metHandleSizeSpin_->setSuffix(QStringLiteral(" px"));
    metHandleSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(QStringLiteral("控制点手柄半径"), QStringLiteral("拖拽调整测量端点时的圆点手柄大小"), metHandleSizeSpin_);

    CardBuilder metUnitCard(metrology, QStringLiteral("单位、精度与自动寻边"), this);
    metUnitCombo_ = new QComboBox(this);
    metUnitCombo_->setFixedWidth(180);
    metUnitCombo_->addItem(QStringLiteral("自动 (已标定用 mm，否则 px)"), 0);
    metUnitCombo_->addItem(QStringLiteral("毫米 (mm)"), 1);
    metUnitCombo_->addItem(QStringLiteral("微米 (µm)"), 2);
    metUnitCombo_->addItem(QStringLiteral("像素 (px)"), 3);
    metUnitCard.addRow(QStringLiteral("默认测量单位"), QStringLiteral("几何长度与面积标注优先采用的显示单位"), metUnitCombo_);
    metDecimalsSpin_ = new QSpinBox(this);
    metDecimalsSpin_->setRange(0, 4);
    metDecimalsSpin_->setSuffix(QStringLiteral(" 位"));
    metDecimalsSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("小数保留位数"), QStringLiteral("控制距离、面积与角度显示的小数位数"), metDecimalsSpin_);
    metShowStatsCheck_ = new QCheckBox(QStringLiteral("显示均值 μ"), this);
    metUnitCard.addRow(QStringLiteral("标注附带灰度统计"), QStringLiteral("在区域/剖面测量标签中同时显示区域平均灰度"), metShowStatsCheck_);
    metSpacingSpin_ = new QDoubleSpinBox(this);
    metSpacingSpin_->setRange(0.0, 10.0);
    metSpacingSpin_->setDecimals(5);
    metSpacingSpin_->setSingleStep(0.01);
    metSpacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    metSpacingSpin_->setFixedWidth(150);
    metUnitCard.addRow(QStringLiteral("默认物理像素尺寸"), QStringLiteral("图像文件未自带标定时使用的默认像素当量"), metSpacingSpin_);
    metEdgeEnabledCheck_ = new QCheckBox(QStringLiteral("启用亚像素寻边"), this);
    metUnitCard.addRow(QStringLiteral("直线测量自动寻边"), QStringLiteral("绘制直线时自动检测工件双边界并计算精确边间距"), metEdgeEnabledCheck_);
    metEdgeModeCombo_ = new QComboBox(this);
    metEdgeModeCombo_->setFixedWidth(180);
    metEdgeModeCombo_->addItem(QStringLiteral("1D 高斯导数卡尺"), 0);
    metEdgeModeCombo_->addItem(QStringLiteral("Steger 亚像素轮廓"), 1);
    metUnitCard.addRow(QStringLiteral("默认寻边算法"), QStringLiteral("新打开图像窗口使用的亚像素边界检测器"), metEdgeModeCombo_);
    metEdgeBandSpin_ = new QSpinBox(this);
    metEdgeBandSpin_->setRange(1, 21);
    metEdgeBandSpin_->setSuffix(QStringLiteral(" px"));
    metEdgeBandSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("寻边搜索带宽"), QStringLiteral("垂直于测线的平均采样带宽"), metEdgeBandSpin_);
    metEdgeSigmaSpin_ = new QDoubleSpinBox(this);
    metEdgeSigmaSpin_->setRange(0.5, 5.0);
    metEdgeSigmaSpin_->setDecimals(2);
    metEdgeSigmaSpin_->setSingleStep(0.25);
    metEdgeSigmaSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("平滑 Sigma"), QStringLiteral("计算边界梯度前的高斯平滑半径"), metEdgeSigmaSpin_);
    metEdgeThreshSpin_ = new QDoubleSpinBox(this);
    metEdgeThreshSpin_->setRange(0.05, 0.85);
    metEdgeThreshSpin_->setDecimals(2);
    metEdgeThreshSpin_->setSingleStep(0.05);
    metEdgeThreshSpin_->setFixedWidth(120);
    metUnitCard.addRow(QStringLiteral("梯度阈值比例"), QStringLiteral("相对最大梯度的最小边缘响应比例"), metEdgeThreshSpin_);
    metEdgePolarityCombo_ = new QComboBox(this);
    metEdgePolarityCombo_->setFixedWidth(180);
    metEdgePolarityCombo_->addItem(QStringLiteral("任意极性"), 0);
    metEdgePolarityCombo_->addItem(QStringLiteral("暗到亮 (上升沿)"), 1);
    metEdgePolarityCombo_->addItem(QStringLiteral("亮到暗 (下降沿)"), 2);
    metUnitCard.addRow(QStringLiteral("边缘极性筛选"), QStringLiteral("按灰度跃变方向筛选工件边界"), metEdgePolarityCombo_);

    CardBuilder chCard(metrology, QStringLiteral("图像十字焦点"), this);
    chDefaultOnCheck_ = new QCheckBox(QStringLiteral("新图像默认显示"), this);
    chCard.addRow(QStringLiteral("默认开启十字焦点"), QStringLiteral("打开新图像时是否自动显示十字参考线"), chDefaultOnCheck_);
    chColorBtn_ = makeColorPicker(QStringLiteral("选择十字焦点颜色"));
    chCard.addRow(QStringLiteral("十字线颜色"), QStringLiteral("图像十字参考线的显示颜色"), chColorBtn_);
    chLineWidthSpin_ = new QSpinBox(this);
    chLineWidthSpin_->setRange(1, 8);
    chLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    chLineWidthSpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("十字线粗细"), QStringLiteral("十字参考线的像素线宽"), chLineWidthSpin_);
    chLineStyleCombo_ = new QComboBox(this);
    chLineStyleCombo_->setFixedWidth(160);
    chLineStyleCombo_->addItem(QStringLiteral("实线"), 0);
    chLineStyleCombo_->addItem(QStringLiteral("虚线"), 1);
    chLineStyleCombo_->addItem(QStringLiteral("点划线"), 2);
    chCard.addRow(QStringLiteral("十字线型"), QStringLiteral("实线、虚线或点划线样式"), chLineStyleCombo_);
    chOpacitySpin_ = new QSpinBox(this);
    chOpacitySpin_->setRange(15, 100);
    chOpacitySpin_->setSuffix(QStringLiteral(" %"));
    chOpacitySpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("十字线透明度"), QStringLiteral("十字参考线的不透明度"), chOpacitySpin_);
    chCenterGapSpin_ = new QSpinBox(this);
    chCenterGapSpin_->setRange(0, 40);
    chCenterGapSpin_->setSuffix(QStringLiteral(" px"));
    chCenterGapSpin_->setFixedWidth(120);
    chCard.addRow(QStringLiteral("中心留空半径"), QStringLiteral("在交点附近留出视野空隙，0 为完全交叉"), chCenterGapSpin_);
    chShowCoordsCheck_ = new QCheckBox(QStringLiteral("显示 (X, Y) 坐标"), this);
    chCard.addRow(QStringLiteral("交点坐标标签"), QStringLiteral("在十字焦点旁显示当前像素坐标"), chShowCoordsCheck_);
    metrology->addStretch();

    // 6. Shortcuts
    shortcutsPageIndex_ = nav->count();
    auto *shortcutsPage = addPage(
        QCoreApplication::translate("CtStudio", "Shortcuts"),
        QCoreApplication::translate("CtStudio", "Customize keyboard shortcuts (Ctrl+S Save Layout is reserved); changes take effect immediately on save."),
        QStringLiteral("keyboard"));
    auto *scFilterRow = new QHBoxLayout;
    shortcutSearchEdit_ = new QLineEdit(this);
    shortcutSearchEdit_->setPlaceholderText(QStringLiteral("筛选命令名称或分组…"));
    auto *resetScBtn = new QPushButton(QStringLiteral("恢复默认快捷键"), this);
    resetScBtn->setProperty("variant", QStringLiteral("secondary"));
    scFilterRow->addWidget(shortcutSearchEdit_, 1);
    scFilterRow->addWidget(resetScBtn);
    shortcutsPage->addLayout(scFilterRow);

    shortcutConflictLabel_ = new QLabel(this);
    shortcutConflictLabel_->setProperty("semanticRole", QStringLiteral("warning"));
    shortcutConflictLabel_->setVisible(false);
    shortcutsPage->addWidget(shortcutConflictLabel_);

    shortcutTable_ = new QTableWidget(0, 4, this);
    shortcutTable_->setHorizontalHeaderLabels(
        {QStringLiteral("分类"), QStringLiteral("命令"),
         QStringLiteral("快捷键"), QStringLiteral("操作")});
    shortcutTable_->verticalHeader()->setVisible(false);
    shortcutTable_->setMinimumHeight(340);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    shortcutTable_->setColumnWidth(0, 145);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    shortcutTable_->setColumnWidth(2, 175);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    shortcutTable_->setColumnWidth(3, 76);
    shortcutsPage->addWidget(shortcutTable_, 1);

    connect(shortcutSearchEdit_, &QLineEdit::textChanged, this, [this](const QString &txt) {
        populateShortcutsTable(txt);
    });
    connect(resetScBtn, &QPushButton::clicked, this, [this]() {
        if (!commands_) return;
        for (const auto &cmd : commands_->commands()) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        populateShortcutsTable(shortcutSearchEdit_->text());
    });

    // 7. Notifications
    auto *notifications = addPage(
        QCoreApplication::translate("CtStudio", "Notifications"),
        QCoreApplication::translate("CtStudio", "Manage Windows system warning notifications and alert sounds; critical errors always appear in-app."),
        QStringLiteral("settings"));
    CardBuilder notifyCard(notifications, QStringLiteral("Windows 系统通知"), this);
    notificationsCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    notifyCard.addRow(QStringLiteral("显示错误与警告系统通知"),
                      QStringLiteral("发生文件读取、布局恢复等实际错误时推送桌面通知"),
                      notificationsCheck_);
    soundCheck_ = new QCheckBox(QStringLiteral("启用"), this);
    notifyCard.addRow(QStringLiteral("通知提示音"),
                      QStringLiteral("弹出桌面通知时播放系统提示音"), soundCheck_);
    auto *testButton = new QPushButton(QStringLiteral("发送测试通知"), this);
    testButton->setProperty("variant", QStringLiteral("secondary"));
    notifyCard.addRow(QStringLiteral("通知通道测试"),
                      QStringLiteral("验证 Windows 桌面通知服务是否可用"), testButton);
    connect(testButton, &QPushButton::clicked, this, [this] {
        if (!NotificationManager::instance().notify(QStringLiteral("CTStudio 测试通知"),
                                                   QStringLiteral("系统通知已连接。"), true))
            QMessageBox::information(this, QStringLiteral("系统通知不可用"),
                                     QStringLiteral("Windows 当前未提供通知；应用内错误提示仍可用。"));
    });
    notifications->addWidget(note(QStringLiteral(
        "双源双探联锁阻断、飞弧告警与采集异常将自动同步推送到告警面板与桌面通知通道。"), this));
    notifications->addStretch();

    // 8. Diagnostics & About
    auto *diagnostics = addPage(
        QCoreApplication::translate("CtStudio", "Diagnostics & About"),
        QCoreApplication::translate("CtStudio", "Configure log filtering and retention, export diagnostic bundles, and view version information."),
        QStringLiteral("text_bullet_list"));
    CardBuilder logCard(diagnostics, QStringLiteral("日志与诊断"), this);
    logLevelCombo_ = new QComboBox(this);
    logLevelCombo_->setFixedWidth(200);
    logLevelCombo_->addItem(QStringLiteral("全部"), static_cast<int>(logging::Level::Trace));
    logLevelCombo_->addItem(QStringLiteral("信息及以上"), static_cast<int>(logging::Level::Info));
    logLevelCombo_->addItem(QStringLiteral("警告及以上"), static_cast<int>(logging::Level::Warn));
    logLevelCombo_->addItem(QStringLiteral("错误"), static_cast<int>(logging::Level::Error));
    logCard.addRow(QStringLiteral("界面日志级别"),
                   QStringLiteral("控制底部采集日志面板显示的最低日志等级"), logLevelCombo_);
    retentionCombo_ = new QComboBox(this);
    retentionCombo_->setFixedWidth(200);
    for (int days : {7, 30, 90})
        retentionCombo_->addItem(QStringLiteral("%1 天").arg(days), days);
    logCard.addRow(QStringLiteral("日志保留期限"),
                   QStringLiteral("启动时自动清理超过保留天数的历史滚动日志文件"),
                   retentionCombo_);
    logFileLabel_ = note(QString(), this);
    logFileLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    logCard.addRow(QStringLiteral("当前日志文件"), QString(), logFileLabel_);
    auto *actions = new QWidget(this);
    auto *actionLayout = new QHBoxLayout(actions);
    actionLayout->setContentsMargins(0, 0, 0, 0);
    actionLayout->setSpacing(8);
    auto *openLog = new QPushButton(QStringLiteral("打开日志目录"), actions);
    openLog->setProperty("variant", QStringLiteral("secondary"));
    auto *exportButton = new QPushButton(QStringLiteral("导出诊断信息…"), actions);
    exportButton->setProperty("variant", QStringLiteral("secondary"));
    actionLayout->addWidget(openLog);
    actionLayout->addWidget(exportButton);
    actionLayout->addStretch();
    logCard.addFullWidthRow(QString(), QString(), actions);
    connect(openLog, &QPushButton::clicked, this, [] {
        const auto path = logging::logFilePath();
        if (!path.empty()) QDesktopServices::openUrl(QUrl::fromLocalFile(
            QString::fromStdWString(path.parent_path().wstring())));
    });
    connect(exportButton, &QPushButton::clicked, this, &SettingsDialog::exportDiagnostics);

    CardBuilder aboutCard(diagnostics, QStringLiteral("关于 CTStudio"), this);
    auto *brandIcon = new QLabel(this);
    brandIcon->setPixmap(QIcon(QStringLiteral(":/ct/ctstudio.ico")).pixmap(48, 48));
    aboutCard.addFullWidthRow({}, {}, brandIcon);
    aboutLabel_ = note(QString(), this);
    aboutLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    aboutCard.addFullWidthRow(QString(), QString(), aboutLabel_);
    manualBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Open User Manual"), this);
    manualBtn_->setObjectName(QStringLiteral("SettingsManualButton"));
    manualBtn_->setProperty("variant", QStringLiteral("secondary"));
    manualBtn_->setIcon(IconManager::instance().icon(QStringLiteral("document_bullet_list"), 16));
    connect(manualBtn_, &QPushButton::clicked, this, [this]() {
        UserManualDialog dialog(this);
        dialog.exec();
    });
    aboutCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "User Manual"),
        QCoreApplication::translate("CtStudio", "Open the complete feature, operation and safety guide."),
        manualBtn_);
    diagnostics->addStretch();

    // 9. Users & RBAC
    rbacPageIndex_ = nav->count();
    auto *rbacPage = addPage(
        QCoreApplication::translate("CtStudio", "Users & Permissions"),
        QCoreApplication::translate("CtStudio", "Manage accounts, 3-role RBAC policies (Operator / Engineer / Admin), and audit log exports."),
        QStringLiteral("shield"));

    CardBuilder sessionCard(rbacPage, QStringLiteral("当前会话"), this);
    auto *sessionWrap = new QWidget(this);
    auto *sessionWrapLay = new QVBoxLayout(sessionWrap);
    sessionWrapLay->setContentsMargins(0, 0, 0, 0);
    sessionWrapLay->setSpacing(6);
    rbacSessionLabel_ = note(QStringLiteral("当前账号：operator · 操作员"), sessionWrap);
    auto *sessionBtns = new QWidget(sessionWrap);
    auto *sessionBtnLayout = new QHBoxLayout(sessionBtns);
    sessionBtnLayout->setContentsMargins(0, 0, 0, 0);
    sessionBtnLayout->setSpacing(6);
    rbacSwitchBtn_ = new QPushButton(QStringLiteral("切换账号 / 登录"), sessionBtns);
    rbacSwitchBtn_->setObjectName(QStringLiteral("RbacSwitchAccountBtn"));
    rbacSwitchBtn_->setProperty("variant", QStringLiteral("primary"));
    rbacChangePwBtn_ = new QPushButton(QStringLiteral("修改当前密码"), sessionBtns);
    rbacChangePwBtn_->setObjectName(QStringLiteral("RbacChangePwBtn"));
    rbacChangePwBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacLockBtn_ = new QPushButton(QStringLiteral("立即锁屏"), sessionBtns);
    rbacLockBtn_->setObjectName(QStringLiteral("RbacLockSessionBtn"));
    rbacLockBtn_->setProperty("variant", QStringLiteral("secondary"));
    sessionBtnLayout->addWidget(rbacSwitchBtn_);
    sessionBtnLayout->addWidget(rbacChangePwBtn_);
    sessionBtnLayout->addWidget(rbacLockBtn_);
    sessionBtnLayout->addStretch();
    sessionWrapLay->addWidget(rbacSessionLabel_);
    sessionWrapLay->addWidget(sessionBtns);
    sessionCard.addFullWidthRow(QString(), QString(), sessionWrap);

    connect(rbacSwitchBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        ui::LoginDialog dlg(&runtime_->auth(), false, this);
        if (dlg.exec() == QDialog::Accepted) {
            refreshRbacPage();
        }
    });
    connect(rbacChangePwBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        ui::LoginDialog dlg(&runtime_->auth(), true, this);
        if (dlg.exec() == QDialog::Accepted) {
            refreshRbacPage();
        }
    });
    connect(rbacLockBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runtime_->auth().lockSession();
        refreshRbacPage();
    });

    CardBuilder policyCard(rbacPage, QStringLiteral("安全策略（仅管理员可修改）"), this);
    auto *policyRow = new QWidget(this);
    auto *policyLayout = new QHBoxLayout(policyRow);
    policyLayout->setContentsMargins(0, 0, 0, 0);
    policyLayout->setSpacing(12);

    rbacMaxFailSpin_ = new QSpinBox(policyRow);
    rbacMaxFailSpin_->setRange(1, 20);
    rbacMaxFailSpin_->setFixedWidth(96);
    rbacMaxFailSpin_->setToolTip(QStringLiteral("连续输错密码达到此次数后临时锁定账号"));

    rbacLockoutSecSpin_ = new QSpinBox(policyRow);
    rbacLockoutSecSpin_->setRange(10, 3600);
    rbacLockoutSecSpin_->setSuffix(QStringLiteral(" 秒"));
    rbacLockoutSecSpin_->setFixedWidth(104);
    rbacLockoutSecSpin_->setToolTip(QStringLiteral("触发防暴力锁定后的自动解锁等待时长"));

    rbacIdleTimeoutSpin_ = new QSpinBox(policyRow);
    rbacIdleTimeoutSpin_->setRange(0, 86400);
    rbacIdleTimeoutSpin_->setSuffix(QStringLiteral(" 秒"));
    rbacIdleTimeoutSpin_->setFixedWidth(104);
    rbacIdleTimeoutSpin_->setToolTip(QStringLiteral("无操作超过该时长自动降级锁定（0 表示禁用）"));

    auto addPolicyField = [policyRow, policyLayout](const QString &labelText, QSpinBox *spin) {
        auto *lbl = new QLabel(labelText, policyRow);
        policyLayout->addWidget(lbl);
        policyLayout->addWidget(spin);
    };
    addPolicyField(QStringLiteral("失败阈值"), rbacMaxFailSpin_);
    addPolicyField(QStringLiteral("锁定时长"), rbacLockoutSecSpin_);
    addPolicyField(QStringLiteral("闲置锁屏"), rbacIdleTimeoutSpin_);
    policyLayout->addStretch(1);
    policyCard.addFullWidthRow(QString(), QString(), policyRow);

    rbacStartupRoleCombo_ = new QComboBox(this);
    rbacStartupRoleCombo_->setObjectName(QStringLiteral("RbacStartupRoleCombo"));
    rbacStartupRoleCombo_->addItem(QCoreApplication::translate("CtStudio", "Operator"), 0);
    rbacStartupRoleCombo_->addItem(QCoreApplication::translate("CtStudio", "Engineer"), 1);
    rbacStartupRoleCombo_->addItem(QCoreApplication::translate("CtStudio", "Admin"), 2);
    rbacStartupRoleCombo_->setToolTip(QCoreApplication::translate(
        "CtStudio", "Default login role automatically applied on next CTStudio startup (only Engineer/Admin can modify; manual lock and idle timeout remain active)"));
    policyCard.addRow(QCoreApplication::translate("CtStudio", "Startup Default Login Role"),
                      QCoreApplication::translate("CtStudio", "Select the initial role entered automatically when opening CTStudio"),
                      rbacStartupRoleCombo_);

    CardBuilder usersCard(rbacPage, QStringLiteral("用户目录与审计管理"), this);
    rbacNoticeLabel_ = note(QStringLiteral("仅管理员账号可新增/修改/删除用户及导出审计日志。"), this);
    usersCard.addFullWidthRow(QString(), QString(), rbacNoticeLabel_);

    rbacUsersTable_ = new QTableWidget(0, 5, this);
    rbacUsersTable_->setObjectName(QStringLiteral("RbacUsersTable"));
    rbacUsersTable_->setHorizontalHeaderLabels(
        {QStringLiteral("用户名"), QStringLiteral("显示名称"), QStringLiteral("角色"),
         QStringLiteral("状态"), QStringLiteral("密码要求")});
    rbacUsersTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    rbacUsersTable_->verticalHeader()->setVisible(false);
    rbacUsersTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    rbacUsersTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    rbacUsersTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    rbacUsersTable_->setMinimumHeight(98);
    rbacUsersTable_->setMaximumHeight(112);
    usersCard.addFullWidthRow(QString(), QString(), rbacUsersTable_);

    auto *userBtns = new QWidget(this);
    auto *userBtnLayout = new QHBoxLayout(userBtns);
    userBtnLayout->setContentsMargins(0, 0, 0, 0);
    userBtnLayout->setSpacing(6);
    rbacCreateUserBtn_ = new QPushButton(QStringLiteral("新建用户"), userBtns);
    rbacCreateUserBtn_->setObjectName(QStringLiteral("RbacCreateUserBtn"));
    rbacCreateUserBtn_->setProperty("variant", QStringLiteral("primary"));
    rbacRoleBtn_ = new QPushButton(QStringLiteral("修改角色"), userBtns);
    rbacRoleBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacResetPwBtn_ = new QPushButton(QStringLiteral("重置密码"), userBtns);
    rbacResetPwBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacToggleEnableBtn_ = new QPushButton(QStringLiteral("启用/停用"), userBtns);
    rbacToggleEnableBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacDeleteUserBtn_ = new QPushButton(QStringLiteral("删除用户"), userBtns);
    rbacDeleteUserBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacExportAuditBtn_ = new QPushButton(QStringLiteral("导出审计…"), userBtns);
    rbacExportAuditBtn_->setProperty("variant", QStringLiteral("secondary"));
    for (auto *b : {rbacCreateUserBtn_, rbacRoleBtn_, rbacResetPwBtn_,
                    rbacToggleEnableBtn_, rbacDeleteUserBtn_, rbacExportAuditBtn_}) {
        userBtnLayout->addWidget(b);
    }
    userBtnLayout->addStretch();
    usersCard.addFullWidthRow(QString(), QString(), userBtns);

    auto selectedUserId = [this]() -> QString {
        if (!rbacUsersTable_ || rbacUsersTable_->currentRow() < 0) return {};
        auto *item = rbacUsersTable_->item(rbacUsersTable_->currentRow(), 0);
        return item ? item->text() : QString();
    };
    connect(rbacCreateUserBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        QDialog dlg(this);
        dlg.setWindowTitle(QStringLiteral("新建系统账号"));
        dlg.setMinimumWidth(340);
        auto *form = new QFormLayout(&dlg);
        auto *idEdit = new QLineEdit(&dlg);
        auto *nameEdit = new QLineEdit(&dlg);
        auto *roleBox = new QComboBox(&dlg);
        roleBox->addItem(QStringLiteral("操作员 (Operator)"), static_cast<int>(acq::UserRole::Operator));
        roleBox->addItem(QStringLiteral("工程师 (Engineer)"), static_cast<int>(acq::UserRole::MaintenanceEngineer));
        roleBox->addItem(QStringLiteral("管理员 (Admin)"), static_cast<int>(acq::UserRole::Admin));
        auto *pwEdit = new QLineEdit(&dlg);
        pwEdit->setEchoMode(QLineEdit::Password);
        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        form->addRow(QStringLiteral("用户名"), idEdit);
        form->addRow(QStringLiteral("显示名称"), nameEdit);
        form->addRow(QStringLiteral("角色"), roleBox);
        form->addRow(QStringLiteral("初始密码 (≥6位)"), pwEdit);
        form->addRow(box);
        connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        if (dlg.exec() != QDialog::Accepted) return;
        std::string err;
        const auto role = static_cast<acq::UserRole>(roleBox->currentData().toInt());
        if (!runtime_->auth().createUser(
                idEdit->text().trimmed().toStdString(),
                nameEdit->text().trimmed().toStdString(),
                pwEdit->text().toStdString(),
                role, true, &err)) {
            QMessageBox::warning(this, QStringLiteral("新建用户失败"), QString::fromStdString(err));
            return;
        }
        runtime_->alarms().recordAudit(
            runtime_->auth().currentRole(), "RBAC", "SYSTEM", {},
            runtime_->devices().nextCommandId(), "createUser",
            idEdit->text().trimmed().toStdString(), true);
        refreshRbacPage();
    });
    connect(rbacRoleBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        const QStringList choices{QStringLiteral("操作员"), QStringLiteral("工程师"), QStringLiteral("管理员")};
        bool ok = false;
        const QString chosen = QInputDialog::getItem(
            this, QStringLiteral("修改账号角色"),
            QStringLiteral("为 %1 选择新角色：").arg(uid), choices, 0, false, &ok);
        if (!ok) return;
        acq::UserRole r = acq::UserRole::Operator;
        if (chosen == QStringLiteral("工程师")) r = acq::UserRole::MaintenanceEngineer;
        else if (chosen == QStringLiteral("管理员")) r = acq::UserRole::Admin;
        std::string err;
        if (!runtime_->auth().setUserRole(uid.toStdString(), r, &err)) {
            QMessageBox::warning(this, QStringLiteral("修改角色失败"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacResetPwBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        bool ok = false;
        const QString pw = QInputDialog::getText(
            this, QStringLiteral("重置用户密码"),
            QStringLiteral("输入 %1 的新临时密码（≥6 位）：").arg(uid),
            QLineEdit::Password, QString(), &ok);
        if (!ok || pw.isEmpty()) return;
        std::string err;
        if (!runtime_->auth().resetUserPassword(uid.toStdString(), pw.toStdString(), true, &err)) {
            QMessageBox::warning(this, QStringLiteral("重置密码失败"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacToggleEnableBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        const int row = rbacUsersTable_->currentRow();
        const bool curEnabled = rbacUsersTable_->item(row, 3)->text() == QStringLiteral("启用");
        std::string err;
        if (!runtime_->auth().setUserEnabled(uid.toStdString(), !curEnabled, &err)) {
            QMessageBox::warning(this, QStringLiteral("操作失败"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacDeleteUserBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        std::string err;
        if (!runtime_->auth().deleteUser(uid.toStdString(), &err)) {
            QMessageBox::warning(this, QStringLiteral("删除失败"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacExportAuditBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_ || !runtime_->auth().hasPermission(security::Permission::ExportAuditLogs)) {
            QMessageBox::warning(this, QStringLiteral("权限不足"),
                                 QStringLiteral("仅管理员可导出脱敏审计记录"));
            return;
        }
        const QString outFile = QFileDialog::getSaveFileName(
            this, QStringLiteral("导出脱敏审计日志"),
            QDir::home().filePath(QStringLiteral("ctstudio-audit-export.json")),
            QStringLiteral("JSON (*.json)"));
        if (outFile.isEmpty()) return;
        std::string err;
        if (!runtime_->alarms().writeRedactedDiagnosticsFile(
                std::filesystem::path(outFile.toStdWString()),
                "{\"exportKind\":\"RBAC_AUDIT\"}", &err)) {
            QMessageBox::warning(this, QStringLiteral("导出失败"), QString::fromStdString(err));
            return;
        }
        QMessageBox::information(this, QStringLiteral("审计导出成功"), outFile);
    });
    rbacPage->addStretch();

    // 10. Plugin Management (Admin-only enable/disable)
    pluginsPageIndex_ = nav->count();
    auto *pluginsPage = addPage(
        QCoreApplication::translate("CtStudio", "Plugin Manager"),
        QCoreApplication::translate("CtStudio", "Inspect discovered pure C ABI algorithm and detector plugins; only Admin can enable/disable plugins (restart required)."),
        QStringLiteral("plug_connected"));

    CardBuilder pluginCard(pluginsPage, QCoreApplication::translate("CtStudio", "Discovered Plugins & Status"), this);
    pluginRestartBanner_ = note(
        QCoreApplication::translate("CtStudio", "Plugin enable state changed. Restart CTStudio to apply changes."), this);
    pluginRestartBanner_->setObjectName(QStringLiteral("PluginRestartBanner"));
    pluginRestartBanner_->setVisible(false);
    pluginCard.addFullWidthRow(QString(), QString(), pluginRestartBanner_);

    pluginRoleNotice_ = note(
        QCoreApplication::translate("CtStudio", "Only Admin accounts can enable/disable plugins; current account is read-only."), this);
    pluginRoleNotice_->setObjectName(QStringLiteral("PluginRoleNotice"));
    pluginCard.addFullWidthRow(QString(), QString(), pluginRoleNotice_);

    pluginsTable_ = new QTableWidget(0, 5, this);
    pluginsTable_->setObjectName(QStringLiteral("PluginsTable"));
    pluginsTable_->setHorizontalHeaderLabels(
        {QCoreApplication::translate("CtStudio", "Plugin Name"),
         QCoreApplication::translate("CtStudio", "Kind"),
         QCoreApplication::translate("CtStudio", "Version / ABI"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Details")});
    pluginsTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    pluginsTable_->verticalHeader()->setVisible(false);
    pluginsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    pluginsTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    pluginsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    pluginsTable_->setMinimumHeight(140);
    pluginsTable_->setMaximumHeight(220);
    pluginCard.addFullWidthRow(QString(), QString(), pluginsTable_);

    auto *pluginBtnRow = new QWidget(this);
    auto *pluginBtnLayout = new QHBoxLayout(pluginBtnRow);
    pluginBtnLayout->setContentsMargins(0, 0, 0, 0);
    pluginBtnLayout->setSpacing(6);
    pluginEnableBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Enable Plugin"), pluginBtnRow);
    pluginEnableBtn_->setObjectName(QStringLiteral("PluginEnableBtn"));
    pluginEnableBtn_->setProperty("variant", QStringLiteral("primary"));
    pluginDisableBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Disable Plugin"), pluginBtnRow);
    pluginDisableBtn_->setObjectName(QStringLiteral("PluginDisableBtn"));
    pluginDisableBtn_->setProperty("variant", QStringLiteral("secondary"));
    pluginRescanBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Rescan"), pluginBtnRow);
    pluginRescanBtn_->setObjectName(QStringLiteral("PluginRescanBtn"));
    pluginRescanBtn_->setProperty("variant", QStringLiteral("secondary"));
    pluginBtnLayout->addWidget(pluginEnableBtn_);
    pluginBtnLayout->addWidget(pluginDisableBtn_);
    pluginBtnLayout->addWidget(pluginRescanBtn_);
    pluginBtnLayout->addStretch(1);
    pluginCard.addFullWidthRow(QString(), QString(), pluginBtnRow);
    pluginsPage->addStretch();

    auto selectedPluginId = [this]() -> QString {
        if (!pluginsTable_) return {};
        const int row = pluginsTable_->currentRow();
        if (row < 0) return {};
        auto *item = pluginsTable_->item(row, 0);
        return item ? item->data(Qt::UserRole).toString() : QString();
    };
    auto updatePluginButtons = [this, selectedPluginId]() {
        if (!pluginEnableBtn_ || !pluginDisableBtn_ || !pluginRescanBtn_) return;
        const bool isAdmin = runtime_ &&
            runtime_->auth().hasPermission(security::Permission::ManagePlugins);
        const bool hasSel = !selectedPluginId().isEmpty();
        pluginEnableBtn_->setEnabled(isAdmin && hasSel);
        pluginDisableBtn_->setEnabled(isAdmin && hasSel);
        pluginRescanBtn_->setEnabled(isAdmin);
    };
    connect(pluginsTable_, &QTableWidget::currentCellChanged, this,
            [updatePluginButtons](int, int, int, int) { updatePluginButtons(); });
    connect(pluginEnableBtn_, &QPushButton::clicked, this, [this, selectedPluginId]() {
        const QString id = selectedPluginId();
        if (id.isEmpty()) return;
        QString err;
        if (!plugins::PluginManager::instance().setPluginEnabled(
                id, true, runtime_ ? &runtime_->auth() : nullptr,
                runtime_ ? &runtime_->alarms() : nullptr, &err)) {
            QMessageBox::warning(this, QStringLiteral("启用插件失败"), err);
            return;
        }
        refreshPluginsPage();
    });
    connect(pluginDisableBtn_, &QPushButton::clicked, this, [this, selectedPluginId]() {
        const QString id = selectedPluginId();
        if (id.isEmpty()) return;
        QString err;
        if (!plugins::PluginManager::instance().setPluginEnabled(
                id, false, runtime_ ? &runtime_->auth() : nullptr,
                runtime_ ? &runtime_->alarms() : nullptr, &err)) {
            QMessageBox::warning(this, QStringLiteral("禁用插件失败"), err);
            return;
        }
        refreshPluginsPage();
    });
    connect(pluginRescanBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_ || !runtime_->auth().hasPermission(security::Permission::ManagePlugins)) {
            QMessageBox::warning(this, QStringLiteral("权限不足"),
                                 QStringLiteral("仅管理员可触发插件重扫"));
            return;
        }
        auto &mgr = plugins::PluginManager::instance();
        mgr.scanAndLoad(mgr.lastConfig(), &runtime_->devices(), &runtime_->alarms());
        refreshPluginsPage();
    });

    const auto t = [](const char *text) { return QCoreApplication::translate("CtStudio", text); };
    const auto addSpin = [this](CardBuilder &card, const QString &label, int min, int max) {
        auto *spin = new QSpinBox(this);
        spin->setRange(min, max);
        card.addRow(label, {}, spin);
        return spin;
    };
    auto *device = addPage(t("Device management settings"), t("Device information and panel refresh preferences."), QStringLiteral("plug_connected"));
    CardBuilder deviceCard(device, t("Device panels"), this);
    deviceCard.addRow(t("Active device pair"), {}, new QLabel(runtime_
        ? detail::friendlyPairShort(runtime_->devices().activePair()) : t("Unavailable"), this));
    deviceRefresh_ = new QCheckBox(t("Refresh automatically while idle"), this);
    deviceRefresh_->setObjectName(QStringLiteral("DeviceAutoRefresh"));
    deviceCard.addRow(t("Detector and motion panels"), {}, deviceRefresh_);
    device->addStretch();

    auto *scan = addPage(t("Scan control settings"), t("Defaults for the next Scan Recipe panel. Existing recipes and active scans keep their values."), QStringLiteral("scan_dash"));
    CardBuilder scanCard(scan, t("Scan recipe defaults"), this);
    scanFlow_ = new QComboBox(this);
    scanFlow_->addItems({t("Area Live Preview (Preview)"), t("Area DR Exposure (Area DR)"),
        t("SZ/DZ Line DR (Line DR)"), t("Area Step CT (Step CT)"),
        t("Area Continuous CT (Cont. CT)"), t("Line Tomography CT (Line CT)")});
    scanCard.addRow(t("Scan Flow"), {}, scanFlow_);
    scanSamples_ = addSpin(scanCard, t("Frames / Projections"), 1, 3600);
    scanSamples_->setObjectName(QStringLiteral("ScanDefaultSamples"));
    scanAverage_ = addSpin(scanCard, t("Frame Averaging"), 1, 64);
    scanDiscard_ = addSpin(scanCard, t("Discard Frames"), 0, 16);
    scan->addStretch();

    auto *aeos = addPage(t("AEOS settings"), t("Defaults for the next AEOS window. Profiles are validated when a session starts."), QStringLiteral("scan_dash"));
    CardBuilder aeosCard(aeos, t("Exposure optimization defaults"), this);
    aeosMode_ = new QComboBox(this);
    aeosMode_->addItems({t("Semi-automatic"), t("Automatic")});
    aeosCard.addRow(t("Default mode"), {}, aeosMode_);
    aeosSearch_ = new QComboBox(this);
    aeosSearch_->addItems({t("Quick search"), t("Complete search")});
    aeosCard.addRow(t("Search strategy"), {}, aeosSearch_);
    aeosBudget_ = addSpin(aeosCard, t("Search budget (seconds)"), 1, 86400);
    aeosBudget_->setObjectName(QStringLiteral("AeosDefaultBudget"));
    aeosProfile_ = new QComboBox(this);
    aeosProfile_->addItem(t("Use the first available profile"), QString());
    aeosProfile_->setEnabled(runtime_ != nullptr);
    if (runtime_) {
        const auto pair = runtime_->devices().activePair();
        aeosPairKey_ = QString::number(static_cast<int>(pair));
        for (const auto &profile : runtime_->catalog().autoExposureProfiles(pair))
            aeosProfile_->addItem(profile.id, profile.id);
    }
    aeosCard.addRow(t("Default profile for this device pair"), {}, aeosProfile_);
    aeos->addStretch();

    auto *imagePage = addPage(t("Detector image"), t("Rotate, flip, then select a region in the corrected image."), QStringLiteral("image"));
    detectorImagePageIndex_ = nav_->count() - 1;
    imagePage_ = new DetectorImagePage(runtime_);
    imagePage->addWidget(imagePage_, 1);
    auto *filters = addPage(QCoreApplication::translate("CtStudio", "Algorithm defaults"),
        QCoreApplication::translate("CtStudio", "Initial parameters for new filter sessions."), QStringLiteral("filter"));
    algorithmsPageIndex_ = nav_->count() - 1;
    algorithms_ = new QComboBox(this);
    algorithms_->setObjectName(QStringLiteral("AlgorithmDefaults"));
    algorithms_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    filters->addWidget(algorithms_);
    auto *forms = new QStackedWidget(this);
    filters->addWidget(forms);
    filters->addStretch();
    connect(algorithms_, &QComboBox::currentIndexChanged, forms, &QStackedWidget::setCurrentIndex);
    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || algo->parameterSchema().empty()) continue;
        const auto id = algo->id();
        auto *page = new QWidget(forms);
        auto *form = new QFormLayout(page);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        forms->addWidget(page);
        algorithms_->addItem(QCoreApplication::translate("CtDynamic", algo->displayName().toUtf8().constData()), id);
        const auto values = AppSettings::instance().filterDefaults(id);
        const auto defaults = algo->defaultParameters();
        const auto translated = [](const QString &text) {
            return text.isEmpty() ? text : QCoreApplication::translate("CtDynamic", text.toUtf8().constData());
        };
        QVector<std::function<void(QVariantMap &, bool)>> fields;
        for (const auto &d : algo->parameterSchema()) {
            QWidget *editor = nullptr;
            const auto value = values.value(d.key, d.defaultValue);
            using Kind = proc::ParameterKind;
            if (d.kind == Kind::Enum) {
                auto *box = new QComboBox(page);
                for (int i = 0; i < d.enumLabels.size(); ++i)
                    box->addItem(translated(d.enumLabels.at(i)), d.enumValues.value(i, d.enumLabels.at(i)));
                box->setCurrentIndex(qMax(0, box->findData(value)));
                editor = box;
            } else if (d.kind == Kind::Int) {
                auto *spin = new QSpinBox(page);
                spin->setRange(int(d.minValue), int(d.maxValue));
                spin->setSingleStep(qMax(1, int(d.step)));
                spin->setValue(value.toInt());
                editor = spin;
            } else if (d.kind == Kind::Double) {
                auto *spin = new QDoubleSpinBox(page);
                spin->setDecimals(d.decimals);
                spin->setRange(d.minValue, d.maxValue);
                spin->setSingleStep(d.step);
                spin->setValue(value.toDouble());
                editor = spin;
            } else if (d.kind == Kind::Bool) {
                auto *box = new QCheckBox(page);
                box->setChecked(value.toBool());
                editor = box;
            } else {
                editor = new QLineEdit(value.toString(), page);
            }
            editor->setObjectName(id + QLatin1Char('.') + d.key);
            editor->setToolTip(translated(d.tooltip));
            form->addRow((translated(d.label) + QLatin1Char(' ') + translated(d.unit)).trimmed(), editor);
            fields.append([editor, d](QVariantMap &out, bool reset) {
                if (auto *box = qobject_cast<QComboBox *>(editor)) {
                    if (reset) box->setCurrentIndex(qMax(0, box->findData(d.defaultValue)));
                    else out.insert(d.key, box->currentData());
                } else {
                    const auto property = editor->metaObject()->userProperty();
                    if (reset) property.write(editor, d.defaultValue);
                    else out.insert(d.key, property.read(editor));
                }
            });
        }
        QVariantMap initial;
        for (const auto &field : fields) field(initial, false);
        algorithmBindings_.append([fields, id, defaults, initial, saved=values](bool reset) mutable {
            QVariantMap params;
            for (const auto &field : fields) field(params, reset);
            if (reset) return;
            QVariantMap overrides;
            for (auto it=params.cbegin(); it!=params.cend(); ++it) {
                if (it.value() == defaults.value(it.key())) continue;
                if (saved.contains(it.key()) || initial.value(it.key()) != it.value())
                    overrides.insert(it.key(), it.value());
            }
            if (overrides != saved) {
                AppSettings::instance().setFilterDefaults(id, overrides);
                saved = overrides;
            }
            initial = params;
        });
    }

    QMap<QString, QPointer<QWidget>> entries;
    for (int i = 0; i < stack->count(); ++i) {
        const auto name = nav->item(i)->text();
        entries.insert(name, stack->widget(i));
        for (auto *label : stack->widget(i)->findChildren<QLabel *>()) {
            const auto title = label->text().trimmed();
            if (!title.isEmpty() && title.size() <= 50 && !title.contains(QLatin1Char('<')))
                entries.insert(name + QStringLiteral(" / ") + title, label);
        }
    }
    QMap<QString, int> filterNames;
    for (int i = 0; i < algorithms_->count(); ++i)
        filterNames.insert(nav->item(nav->count() - 1)->text() + QStringLiteral(" / ") + algorithms_->itemText(i), i);
    auto *matches = new QCompleter(entries.keys() + filterNames.keys(), search);
    matches->setFilterMode(Qt::MatchContains);
    matches->setCaseSensitivity(Qt::CaseInsensitive);
    search->setCompleter(matches);
    connect(matches, qOverload<const QString &>(&QCompleter::activated), this,
        [this, entries, filterNames](const QString &text) {
            if (filterNames.contains(text)) {
                algorithms_->setCurrentIndex(filterNames.value(text));
                reveal(algorithms_);
            } else {
                reveal(entries.value(text));
            }
        });
    nav->setCurrentRow(0);

    // 底部操作栏
    auto *footer = new QWidget(this);
    footer->setObjectName(QStringLiteral("SettingsFooter"));
    auto *footerLayout = new QHBoxLayout(footer);
    footerLayout->setContentsMargins(20, 12, 20, 12);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok |
        QDialogButtonBox::Cancel | QDialogButtonBox::RestoreDefaults | QDialogButtonBox::Apply, footer);
    auto *apply = buttons->button(QDialogButtonBox::Apply);
    apply->setText(QCoreApplication::translate("CtStudio", "Apply"));
    connect(apply, &QPushButton::clicked, this, [this] { saveToSettings(); });
    if (auto *ok = buttons->button(QDialogButtonBox::Ok)) {
        ok->setText(QCoreApplication::translate("CtStudio", "Save Settings"));
        ok->setProperty("variant", QStringLiteral("primary"));
        ok->setDefault(true);
    }
    if (auto *cancel = buttons->button(QDialogButtonBox::Cancel)) {
        cancel->setText(QCoreApplication::translate("CtStudio", "Cancel"));
        cancel->setProperty("variant", QStringLiteral("secondary"));
    }
    if (auto *restore = buttons->button(QDialogButtonBox::RestoreDefaults)) {
        restore->setText(QCoreApplication::translate("CtStudio", "Reset this section"));
        restore->setProperty("variant", QStringLiteral("secondary"));
    }
    connect(nav, &QListWidget::currentRowChanged, buttons, [this, buttons](int row) {
        buttons->button(QDialogButtonBox::RestoreDefaults)->setEnabled(row < rbacPageIndex_ || row > pluginsPageIndex_);
    });
    footerLayout->addWidget(buttons);
    root->addWidget(footer);

    connect(buttons, &QDialogButtonBox::accepted, this, [this] {
        if (saveToSettings()) accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(buttons->button(QDialogButtonBox::RestoreDefaults), &QPushButton::clicked,
            this, &SettingsDialog::resetToDialogDefaults);
}

void SettingsDialog::applyPreview() {
    appearanceDirty_ = true;
    auto &settings = AppSettings::instance();
    settings.setFontScale(fontScaleCombo_->currentData().toInt());
    settings.setInterfaceDensity(densityCombo_->currentData().toInt());
    settings.setHighContrast(contrastCheck_->isChecked());
    const int mode = themeCombo_->currentIndex() >= 0
                         ? themeCombo_->currentData().toInt()
                         : static_cast<int>(settings.themeMode());
    theme::applyAppearance(mode);
}

void SettingsDialog::loadFromSettings() {
    auto &s = AppSettings::instance();
    const QSignalBlocker blockTheme(themeCombo_);
    const QSignalBlocker blockFont(fontScaleCombo_);
    const QSignalBlocker blockDensity(densityCombo_);
    const QSignalBlocker blockContrast(contrastCheck_);
    restoreLayoutCheck_->setChecked(s.restoreLayoutOnStartup());
    autoSaveLayoutCheck_->setChecked(s.autoSaveLayoutOnClose());
    maximizeCheck_->setChecked(s.maximizeOnStartup());
    closeActionCombo_->setCurrentIndex(closeActionCombo_->findData(static_cast<int>(s.closeAction())));
    trayNoticeCheck_->setChecked(s.trayMinimizeNotice());
    trayNoticeCheck_->setEnabled(s.minimizeToTrayOnClose());
    calibrationDirectory_->setText(s.calibrationDirectory());
    averageMode_->setCurrentIndex(s.frameAverageMode());
    rawWidth_->setValue(s.lastRawWidth());
    rawHeight_->setValue(s.lastRawHeight());
    rawHeader_->setValue(s.lastRawHeaderBytes());
    rawType_->setCurrentIndex(s.lastRawPixelType());
    rawEndian_->setChecked(s.lastRawBigEndian());
    confirmMultipleCheck_->setChecked(s.confirmCloseMultipleImages());
    confirmExitCheck_->setChecked(s.confirmExit());
    fitNewImageCheck_->setChecked(s.fitNewImageWindow());
    themeCombo_->setCurrentIndex(themeCombo_->findData(static_cast<int>(s.themeMode())));
    fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(s.fontScale()));
    densityCombo_->setCurrentIndex(densityCombo_->findData(s.interfaceDensity()));
    if (languageCombo_) {
        const QSignalBlocker blockLang(languageCombo_);
        languageCombo_->setCurrentIndex(qMax(0, languageCombo_->findData(s.language())));
        if (languageRestartHint_) {
            languageRestartHint_->setVisible(s.language() != i18n::activeLocale());
        }
    }
    contrastCheck_->setChecked(s.highContrast());
    if (reducedMotionCheck_) reducedMotionCheck_->setChecked(s.reducedMotion());
    imageDirectoryEdit_->setText(s.lastImageDirectory());
    exportDirectoryEdit_->setText(s.exportDirectory());
    const auto capture=s.captureOptions();
    captureCache_->setValue(capture.cacheGiB);
    captureDirectory_->setText(capture.root);
    captureDr_->setCurrentIndex(captureDr_->findData(capture.dr));
    captureCt_->setCurrentIndex(captureCt_->findData(capture.ct));
    exportFormatCombo_->setCurrentIndex(qMax(0, exportFormatCombo_->findData(s.exportFormat())));
    exportContentCombo_->setCurrentIndex(exportContentCombo_->findData(s.exportContent()));
    pixelProbeCheck_->setChecked(s.showPixelProbe());

    // Processing page
    procApplyRawCheck_->setChecked(s.defaultApplyOnRaw());
    procAutoWlLowSpin_->setValue(s.autoWlLowPercent());
    procAutoWlHighSpin_->setValue(s.autoWlHighPercent());
    procDefaultGammaSpin_->setValue(s.defaultGamma());
    procHistBinsCombo_->setCurrentIndex(qMax(0, procHistBinsCombo_->findData(s.histogramBins())));
    procLivePreviewCheck_->setChecked(s.filterLivePreview());
    setColorButtonHex(procDefectColorBtn_, s.defectOverlayColor());
    procDefectOpacitySpin_->setValue(s.defectOverlayOpacity());
    procFftLogCheck_->setChecked(s.fftLogScaleDefault());
    procAlignModeCombo_->setCurrentIndex(qMax(0, procAlignModeCombo_->findData(s.multiImageAlignMode())));

    // Metrology & Crosshair page
    setColorButtonHex(metColorBtn_, s.measurementColor());
    setColorButtonHex(metSelColorBtn_, s.measurementSelectedColor());
    setColorButtonHex(metTextColorBtn_, s.measurementTextColor());
    setColorButtonHex(metBgColorBtn_, s.measurementLabelBgColor());
    metLineWidthSpin_->setValue(s.measurementLineWidth());
    metFontSizeSpin_->setValue(s.measurementFontSize());
    metOpacitySpin_->setValue(s.measurementOpacity());
    metBgOpacitySpin_->setValue(s.measurementLabelBgOpacity());
    metHandleSizeSpin_->setValue(s.measurementHandleSize());
    metUnitCombo_->setCurrentIndex(qMax(0, metUnitCombo_->findData(s.measurementUnit())));
    metDecimalsSpin_->setValue(s.measurementDecimals());
    metShowStatsCheck_->setChecked(s.measurementShowStats());
    metSpacingSpin_->setValue(s.defaultPixelSpacingMm());
    metEdgeEnabledCheck_->setChecked(s.edgeDetectEnabled());
    metEdgeModeCombo_->setCurrentIndex(qMax(0, metEdgeModeCombo_->findData(s.edgeDetectMode())));
    metEdgeBandSpin_->setValue(s.edgeDetectBandWidth());
    metEdgeSigmaSpin_->setValue(s.edgeDetectSmoothSigma());
    metEdgeThreshSpin_->setValue(s.edgeDetectThresholdRatio());
    metEdgePolarityCombo_->setCurrentIndex(qMax(0, metEdgePolarityCombo_->findData(s.edgeDetectPolarity())));

    chDefaultOnCheck_->setChecked(s.crosshairEnabledByDefault());
    setColorButtonHex(chColorBtn_, s.crosshairColor());
    chLineWidthSpin_->setValue(s.crosshairLineWidth());
    chLineStyleCombo_->setCurrentIndex(qMax(0, chLineStyleCombo_->findData(s.crosshairLineStyle())));
    chOpacitySpin_->setValue(s.crosshairOpacity());
    chCenterGapSpin_->setValue(s.crosshairCenterGap());
    chShowCoordsCheck_->setChecked(s.crosshairShowCoords());

    // Shortcuts page
    pendingShortcuts_.clear();
    if (commands_) {
        for (const auto &cmd : commands_->commands()) {
            if (cmd.action) pendingShortcuts_.insert(cmd.id, cmd.action->shortcut());
        }
    }
    populateShortcutsTable();

    notificationsCheck_->setChecked(s.notificationsEnabled());
    soundCheck_->setChecked(s.notificationSound());
    logLevelCombo_->setCurrentIndex(logLevelCombo_->findData(s.minimumLogLevel()));
    retentionCombo_->setCurrentIndex(retentionCombo_->findData(s.logRetentionDays()));
    const auto path = logging::logFilePath();
    logFileLabel_->setText(path.empty() ? QStringLiteral("未初始化")
        : QString::fromStdWString(path.filename().wstring()));
    if (!path.empty()) logFileLabel_->setToolTip(QString::fromStdWString(path.wstring()));
    aboutLabel_->setText(QStringLiteral("CTStudio %1 · Qt %2\n"
        "Fluent Icons / SARibbon：MIT · QWindowKit：Apache-2.0 · Qt ADS：LGPL-2.1\n"
        "设置文件：%3")
        .arg(QCoreApplication::applicationVersion(), QString::fromLatin1(qVersion()),
             s.filePath()));
    refreshRbacPage();
}

void SettingsDialog::refreshRbacPage() {
    if (!rbacSessionLabel_) return;
    if (!runtime_) {
        rbacSessionLabel_->setText(QStringLiteral("未绑定运行时（独立设置模式）"));
        for (auto *w : QList<QWidget *>{rbacSwitchBtn_, rbacChangePwBtn_, rbacLockBtn_,
                                       rbacMaxFailSpin_, rbacLockoutSecSpin_, rbacIdleTimeoutSpin_,
                                       rbacCreateUserBtn_, rbacRoleBtn_, rbacResetPwBtn_,
                                       rbacToggleEnableBtn_, rbacDeleteUserBtn_, rbacExportAuditBtn_}) {
            if (w) w->setEnabled(false);
        }
        return;
    }
    auto &auth = runtime_->auth();
    const bool locked = auth.isLocked();
    const auto role = auth.currentRole();
    const bool isAdmin = auth.hasPermission(security::Permission::ManageUsers);
    const auto roleLabel = [](acq::UserRole r) {
        switch (r) {
        case acq::UserRole::Operator: return QStringLiteral("操作员");
        case acq::UserRole::MaintenanceEngineer: return QStringLiteral("工程师");
        case acq::UserRole::Admin: return QStringLiteral("管理员");
        }
        return QStringLiteral("操作员");
    };
    rbacSessionLabel_->setText(
        QStringLiteral("当前账号：%1 · 角色：%2 · 状态：%3")
            .arg(QString::fromStdString(auth.currentUserId()),
                 roleLabel(role),
                 locked ? QStringLiteral("已锁屏（受限为操作员）")
                        : (auth.mustChangePassword() ? QStringLiteral("正常（建议改密）")
                                                     : QStringLiteral("已认证"))));
    rbacSwitchBtn_->setEnabled(true);
    rbacChangePwBtn_->setEnabled(!locked);
    rbacLockBtn_->setEnabled(!locked);

    const auto pol = auth.securityPolicy();
    rbacMaxFailSpin_->setValue(pol.maxFailedAttempts);
    rbacLockoutSecSpin_->setValue(pol.lockoutSeconds);
    rbacIdleTimeoutSpin_->setValue(pol.idleTimeoutSeconds);
    rbacMaxFailSpin_->setEnabled(isAdmin);
    rbacLockoutSecSpin_->setEnabled(isAdmin);
    rbacIdleTimeoutSpin_->setEnabled(isAdmin);
    if (rbacStartupRoleCombo_) {
        const QSignalBlocker blockRole(rbacStartupRoleCombo_);
        const int idx = rbacStartupRoleCombo_->findData(AppSettings::instance().defaultStartupRole());
        rbacStartupRoleCombo_->setCurrentIndex(idx >= 0 ? idx : 0);
        // A5 hardening: Only unlocked Admin may modify the default startup role setting.
        rbacStartupRoleCombo_->setEnabled(isAdmin);
    }

    rbacNoticeLabel_->setVisible(!isAdmin);
    for (auto *btn : {rbacCreateUserBtn_, rbacRoleBtn_, rbacResetPwBtn_,
                      rbacToggleEnableBtn_, rbacDeleteUserBtn_, rbacExportAuditBtn_}) {
        btn->setEnabled(isAdmin);
    }

    const auto list = auth.users();
    rbacUsersTable_->setRowCount(static_cast<int>(list.size()));
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const auto &u = list[static_cast<std::size_t>(i)];
        rbacUsersTable_->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(u.userId)));
        rbacUsersTable_->setItem(i, 1, new QTableWidgetItem(QString::fromStdString(u.displayName)));
        rbacUsersTable_->setItem(i, 2, new QTableWidgetItem(roleLabel(u.role)));
        rbacUsersTable_->setItem(i, 3, new QTableWidgetItem(u.enabled ? QStringLiteral("启用") : QStringLiteral("停用")));
        rbacUsersTable_->setItem(i, 4, new QTableWidgetItem(u.mustChangePassword ? QStringLiteral("首次需改密") : QStringLiteral("正常")));
    }
    refreshPluginsPage();
    if (imagePage_) imagePage_->refreshFromRuntime();
}

void SettingsDialog::refreshPluginsPage() {
    if (!pluginsTable_) return;
    auto &mgr = plugins::PluginManager::instance();
    const bool isAdmin = runtime_ &&
        runtime_->auth().hasPermission(security::Permission::ManagePlugins);
    if (pluginRestartBanner_) {
        pluginRestartBanner_->setVisible(mgr.restartRequired());
    }
    if (pluginRoleNotice_) {
        pluginRoleNotice_->setText(
            isAdmin
                ? QStringLiteral("管理员模式：选中插件后可启用或禁用（变更将在下次启动 CTStudio 时生效）。")
                : QStringLiteral("仅管理员账号（Admin）可启用或禁用插件；当前账号为只读查看模式。"));
    }

    const auto list = mgr.records();
    const QSignalBlocker blockTable(pluginsTable_);
    pluginsTable_->setRowCount(static_cast<int>(list.size()));
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const auto &r = list[static_cast<std::size_t>(i)];
        auto *nameItem = new QTableWidgetItem(r.name);
        nameItem->setData(Qt::UserRole, r.id);
        nameItem->setToolTip(r.id + QStringLiteral("\n") + r.libraryPath);
        const QString kindLabel = (r.kind == QStringLiteral("detector"))
                                      ? QStringLiteral("探测器")
                                      : QStringLiteral("算法");
        const QString verLabel = QStringLiteral("%1 (ABI %2.%3)")
                                     .arg(r.version)
                                     .arg(r.abiMajor)
                                     .arg(r.abiMinor);
        QString statusText = plugins::pluginStateLabel(r.state);
        if (mgr.restartRequired() && r.disabledInSettings != (r.state == plugins::PluginState::DisabledByAdmin)) {
            statusText += QStringLiteral(" · 待重启");
        }
        pluginsTable_->setItem(i, 0, nameItem);
        pluginsTable_->setItem(i, 1, new QTableWidgetItem(kindLabel));
        pluginsTable_->setItem(i, 2, new QTableWidgetItem(verLabel));
        pluginsTable_->setItem(i, 3, new QTableWidgetItem(statusText));
        pluginsTable_->setItem(i, 4, new QTableWidgetItem(r.message));
    }
    if (!list.empty() && pluginsTable_->currentRow() < 0) {
        pluginsTable_->setCurrentCell(0, 0);
    }
    const bool hasRow = (pluginsTable_->currentRow() >= 0);
    if (pluginEnableBtn_) pluginEnableBtn_->setEnabled(isAdmin && hasRow);
    if (pluginDisableBtn_) pluginDisableBtn_->setEnabled(isAdmin && hasRow);
    if (pluginRescanBtn_) pluginRescanBtn_->setEnabled(isAdmin);
}

void SettingsDialog::reveal(QWidget *control) {
    if (!control) return;
    auto *stack = findChild<QStackedWidget *>(QStringLiteral("SettingsStack"));
    for (int i = 0; i < stack->count(); ++i) {
        auto *scroll = qobject_cast<QScrollArea *>(stack->widget(i));
        if (!scroll || (scroll != control && !scroll->isAncestorOf(control))) continue;
        nav_->setCurrentRow(i);
        sectionAnchor_ = control;
        setProperty("settingsAnchor", QVariant::fromValue(control));
        QTimer::singleShot(0, control, [scroll, control] {
            if (control == scroll) scroll->verticalScrollBar()->setValue(0);
            else scroll->ensureWidgetVisible(control);
            if (control->focusPolicy() != Qt::NoFocus) control->setFocus();
        });
        return;
    }
}

void SettingsDialog::loadAcquisitionDefaults() {
    const auto defaults = AppSettings::instance().acquisitionDefaults();
    deviceRefresh_->setChecked(defaults.autoRefreshDevicePanels);
    scanFlow_->setCurrentIndex(defaults.scanFlow);
    scanSamples_->setValue(defaults.samples);
    scanAverage_->setValue(defaults.averageFrames);
    scanDiscard_->setValue(defaults.discardFrames);
    aeosMode_->setCurrentIndex(defaults.aeosMode);
    aeosSearch_->setCurrentIndex(defaults.aeosSearch);
    aeosBudget_->setValue(defaults.aeosBudgetSeconds);
    aeosProfile_->setCurrentIndex(qMax(0, aeosProfile_->findData(
        defaults.aeosProfiles.value(aeosPairKey_).toString())));
}

void SettingsDialog::saveAcquisitionDefaults() {
    auto &settings = AppSettings::instance();
    auto defaults = settings.acquisitionDefaults();
    defaults.autoRefreshDevicePanels = deviceRefresh_->isChecked();
    defaults.scanFlow = scanFlow_->currentIndex();
    defaults.samples = scanSamples_->value();
    defaults.averageFrames = scanAverage_->value();
    defaults.discardFrames = scanDiscard_->value();
    defaults.aeosMode = aeosMode_->currentIndex();
    defaults.aeosSearch = aeosSearch_->currentIndex();
    defaults.aeosBudgetSeconds = aeosBudget_->value();
    if (!aeosPairKey_.isEmpty())
        defaults.aeosProfiles.insert(aeosPairKey_, aeosProfile_->currentData().toString());
    settings.setAcquisitionDefaults(defaults);
}

void SettingsDialog::openForGroup(const QString &page, const QString &group) {
    const auto t = [](const char *text) { return QCoreApplication::translate("CtStudio", text); };
    setWindowTitle(t("%1 settings").arg(group));
    setProperty("settingsGroup", group);
    for (auto *jump : findChildren<QPushButton *>())
        if (jump->objectName().startsWith(QStringLiteral("settingsJump."))) delete jump;
    // Keep both parameter anchors directly reachable after merging two groups.
    const auto addLink = [this](const QString &label, const QString &id) {
        auto *footer = findChild<QWidget *>(QStringLiteral("SettingsFooter"));
        auto *box = footer->findChild<QDialogButtonBox *>();
        auto *jump = box->addButton(label, QDialogButtonBox::ActionRole);
        jump->setObjectName(QStringLiteral("settingsJump.") + id);
        connect(jump, &QPushButton::clicked, this, [this, id] { openForCommand(id); });
    };
    if (group == t("Display Adjustments")) addLink(t("Histogram"), QStringLiteral("ct.display.wl_hist"));
    if (group == t("Appearance & Interaction")) addLink(t("Interaction"), QStringLiteral("ct.settings.interaction"));
    if (group == t("Diagnostics & About")) addLink(t("About"), QStringLiteral("ct.settings.about"));
    const std::pair<const char *, const char *> targets[] = {{"Display Adjustments", "ct.display.auto_wl"},
                                                             {"Appearance & Interaction", "ct.settings.open"},
                                                             {"Diagnostics & About", "ct.diag.bundle"},
                                                             {"Open & Import", "ct.image.open_raw"},
                                                             {"Batch Processing", "ct.batch.convert"},
                                                             {"Save & Export", "ct.image.save"},
                                                             {"Sample Images", "ct.image.demo"},
                                                             {"Application", "ct.app.quit"},
                                                             {"Image Window", "ct.image.close"},
                                                             {"Zoom & Rotate", "ct.image.fit"},
                                                             {"Crosshair", "ct.image.crosshair"},
                                                             {"Histogram", "ct.display.wl_hist"},
                                                             {"Window / Level", "ct.display.auto_wl"},
                                                             {"Calibration & Averaging", "ct.calib.dark"},
                                                             {"Denoise", "ct.proc.denoise.mean"},
                                                             {"Contrast", "ct.proc.enhance.clahe"},
                                                             {"Sharpen", "ct.proc.enhance.usm"},
                                                             {"Frequency", "ct.proc.freq.fft"},
                                                             {"Morphology", "ct.proc.morph.ops"},
                                                             {"Restoration", "ct.proc.restore.deconv"},
                                                             {"Registration & Fusion", "ct.multi.register"},
                                                             {"Geometric Measurement", "ct.measure.pan"},
                                                             {"Edge Detection", "ct.measure.settings"},
                                                             {"Scale", "ct.measure.spacing"},
                                                             {"Split", "ct.workspace.split.right"},
                                                             {"Arrange Windows", "ct.workspace.save"},
                                                             {"Dock Panels", "ct.workspace.save"},
                                                             {"Results", "ct.measure.list"},
                                                             {"Layouts", "ct.workspace.save"},
                                                             {"Appearance", "ct.settings.open"},
                                                             {"Interaction", "ct.settings.interaction"},
                                                             {"Notifications", "ct.settings.notifications"},
                                                             {"Diagnostics", "ct.diag.bundle"},
                                                             {"About", "ct.settings.about"},
                                                             {"Shortcuts", "ct.settings.shortcuts"},
                                                             {"Safety & Status", "ct.acq.beamoff"}};
    if (group == t("Devices")) reveal(deviceRefresh_);
    else if (group == t("Scan Control")) reveal(scanFlow_);
    else if (group == t("AEOS")) reveal(aeosMode_);
    else {
        for (const auto &[label, id] : targets) {
            if (group != t(label)) continue;
            openForCommand(QString::fromLatin1(id));
            return;
        }
        // Groups of commands with no independent parameters share scoped shortcuts.
        shortcutCategory_ = page + QStringLiteral(" / ") + group;
        populateShortcutsTable(shortcutSearchEdit_->text());
        reveal(shortcutSearchEdit_);
    }
}

void SettingsDialog::openForCommand(const QString &id) {
    if (id == QStringLiteral("ct.settings.about")) reveal(aboutLabel_);
    else if (id == QStringLiteral("ct.help.manual")) reveal(manualBtn_);
    else if (id == QStringLiteral("ct.settings.shortcuts")) reveal(shortcutSearchEdit_);
    else if (id == QStringLiteral("ct.settings.notifications")) reveal(notificationsCheck_);
    else if (id == QStringLiteral("ct.settings.interaction") || id == QStringLiteral("ct.app.quit")) reveal(closeActionCombo_);
    else if (id.startsWith(QStringLiteral("ct.log.")) || id.startsWith(QStringLiteral("ct.diag."))) reveal(logLevelCombo_);
    else if (id.startsWith(QStringLiteral("ct.workspace.")) || id.startsWith(QStringLiteral("ct.device.panel."))) reveal(restoreLayoutCheck_);
    else if (id.startsWith(QStringLiteral("ct.auth.")) || id == QStringLiteral("ct.acq.beamoff")) reveal(rbacSwitchBtn_);
    else if (id.startsWith("ct.batch."))
        reveal(exportDirectoryEdit_);
    else if (id.startsWith(QStringLiteral("ct.image.save"))) reveal(exportFormatCombo_);
    else if (id == QStringLiteral("ct.image.crosshair")) reveal(chDefaultOnCheck_);
    else if (id.startsWith(QStringLiteral("ct.image.sample")) || id == QStringLiteral("ct.image.demo")) reveal(fitNewImageCheck_);
    else if (id == QStringLiteral("ct.image.new") || id.startsWith(QStringLiteral("ct.image.open")) ||
             id == QStringLiteral("ct.image.files")) reveal(rawWidth_);
    else if (id.startsWith(QStringLiteral("ct.image.close"))) reveal(confirmMultipleCheck_);
    else if (id.startsWith(QStringLiteral("ct.image."))) reveal(fitNewImageCheck_);
    else if (id == QStringLiteral("ct.display.wl_hist")) reveal(procHistBinsCombo_);
    else if (id.startsWith(QStringLiteral("ct.display."))) reveal(procAutoWlLowSpin_);
    else if (id.startsWith(QStringLiteral("ct.multi."))) reveal(procAlignModeCombo_);
    else if (id == QStringLiteral("ct.proc.freq.fft")) reveal(procFftLogCheck_);
    else if (id == QStringLiteral("ct.measure.spacing")) reveal(metSpacingSpin_);
    else if (id == QStringLiteral("ct.measure.settings")) reveal(metEdgeEnabledCheck_);
    else if (id.startsWith(QStringLiteral("ct.measure.undo")) || id == QStringLiteral("ct.measure.redo")) reveal(shortcutSearchEdit_);
    else if (id == QStringLiteral("ct.measure.list") || id == QStringLiteral("ct.measure.clear") ||
             id == QStringLiteral("ct.measure.profile_chart")) reveal(metUnitCombo_);
    else if (id.startsWith(QStringLiteral("ct.measure."))) reveal(metColorBtn_);
    else if (id.startsWith(QStringLiteral("ct.calib."))) reveal(calibrationDirectory_);
    else if (id.startsWith(QStringLiteral("ct.proc."))) {
        QString key = id.mid(8);
        if (key == QStringLiteral("enhance.invert")) key = QStringLiteral("enhance.clahe");
        const int index = algorithms_->findData(key);
        if (index >= 0) {
            algorithms_->setCurrentIndex(index);
            reveal(algorithms_);
        } else if (key.startsWith(QStringLiteral("calib."))) reveal(procDefectColorBtn_);
        else reveal(procLivePreviewCheck_);
    } else reveal(themeCombo_);
}

void SettingsDialog::resetToDialogDefaults() {
    // A launcher narrows reset to its target. Direct sidebar navigation
    // clears the anchor, so a page opened manually resets the entire page.
    if (detectorImagePageIndex_ >= 0 && nav_->currentRow() == detectorImagePageIndex_ && imagePage_) {
        imagePage_->reset();
        return;
    }
    switch (nav_->currentRow()) {
    case 0:
        {
            const QSignalBlocker blockTheme(themeCombo_);
            const QSignalBlocker blockFont(fontScaleCombo_);
            const QSignalBlocker blockDensity(densityCombo_);
            const QSignalBlocker blockContrast(contrastCheck_);
            themeCombo_->setCurrentIndex(0);
            fontScaleCombo_->setCurrentIndex(fontScaleCombo_->findData(100));
            densityCombo_->setCurrentIndex(densityCombo_->findData(1));
            if (languageCombo_) {
                languageCombo_->setCurrentIndex(qMax(0, languageCombo_->findData(QStringLiteral("zh_CN"))));
                if (languageRestartHint_) {
                    languageRestartHint_->setVisible(QStringLiteral("zh_CN") != i18n::activeLocale());
                }
            }
            contrastCheck_->setChecked(false);
            if (reducedMotionCheck_) reducedMotionCheck_->setChecked(false);
        }
        applyPreview();
        break;
    case 1: {
        const bool scoped = sectionAnchor_ == restoreLayoutCheck_ || sectionAnchor_ == closeActionCombo_ || sectionAnchor_ == confirmMultipleCheck_;
        if (!scoped || sectionAnchor_ == restoreLayoutCheck_) {
            restoreLayoutCheck_->setChecked(true);
            autoSaveLayoutCheck_->setChecked(true);
            maximizeCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == closeActionCombo_ || sectionAnchor_ == confirmMultipleCheck_) {
            closeActionCombo_->setCurrentIndex(closeActionCombo_->findData(static_cast<int>(AppSettings::CloseAction::Tray)));
            trayNoticeCheck_->setChecked(true);
            confirmMultipleCheck_->setChecked(true);
            confirmExitCheck_->setChecked(false);
        }
        break;
    }
    case 2: {
        const bool scoped = sectionAnchor_ == fitNewImageCheck_ || sectionAnchor_ == rawWidth_ || sectionAnchor_ == exportFormatCombo_;
        if (!scoped || sectionAnchor_ == fitNewImageCheck_) {
            fitNewImageCheck_->setChecked(true);
            pixelProbeCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == rawWidth_) {
            imageDirectoryEdit_->clear();
            if (!scoped) {
                const ct::acq::CaptureOptions capDefaults;
                captureDirectory_->clear();
                captureDr_->setCurrentIndex(qMax(0, captureDr_->findData(capDefaults.dr)));
                captureCt_->setCurrentIndex(qMax(0, captureCt_->findData(capDefaults.ct)));
                captureCache_->setValue(capDefaults.cacheGiB);
            }
            rawWidth_->setValue(1024);
            rawHeight_->setValue(1024);
            rawType_->setCurrentIndex(1);
            rawHeader_->setValue(0);
            rawEndian_->setChecked(false);
        }
        if (!scoped || sectionAnchor_ == exportFormatCombo_) {
            exportDirectoryEdit_->clear();
            exportFormatCombo_->setCurrentIndex(0);
            exportContentCombo_->setCurrentIndex(0);
        }
        break;
    }
    case 3: {
        const bool scoped = sectionAnchor_ == calibrationDirectory_ || sectionAnchor_ == procLivePreviewCheck_ || sectionAnchor_ == procAutoWlLowSpin_ || sectionAnchor_ == procHistBinsCombo_ || sectionAnchor_ == procFftLogCheck_ || sectionAnchor_ == procAlignModeCombo_;
        if (!scoped || sectionAnchor_ == calibrationDirectory_) {
            averageMode_->setCurrentIndex(0);
            calibrationDirectory_->clear();
            setColorButtonHex(procDefectColorBtn_, QStringLiteral("#FF3C3C"));
            procDefectOpacitySpin_->setValue(75);
        }
        if (!scoped || sectionAnchor_ == procLivePreviewCheck_) {
            procApplyRawCheck_->setChecked(true);
            procLivePreviewCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == procAutoWlLowSpin_) {
            procAutoWlLowSpin_->setValue(0.5);
            procAutoWlHighSpin_->setValue(99.5);
            procDefaultGammaSpin_->setValue(1.0);
        }
        if (!scoped || sectionAnchor_ == procHistBinsCombo_) {
            procHistBinsCombo_->setCurrentIndex(1);
        }
        if (!scoped || sectionAnchor_ == procFftLogCheck_) {
            procFftLogCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == procAlignModeCombo_) {
            procAlignModeCombo_->setCurrentIndex(0);
        }
        break;
    }
    case 4: {
        const bool scoped = sectionAnchor_ == metColorBtn_ || sectionAnchor_ == metUnitCombo_ || sectionAnchor_ == metSpacingSpin_ || sectionAnchor_ == metEdgeEnabledCheck_ || sectionAnchor_ == chDefaultOnCheck_;
        if (!scoped || sectionAnchor_ == metColorBtn_) {
            setColorButtonHex(metColorBtn_, QStringLiteral("#3CE1FF"));
            setColorButtonHex(metSelColorBtn_, QStringLiteral("#FFBE32"));
            setColorButtonHex(metTextColorBtn_, QStringLiteral("#F5F7FA"));
            setColorButtonHex(metBgColorBtn_, QStringLiteral("#12161E"));
            metLineWidthSpin_->setValue(2);
            metFontSizeSpin_->setValue(10);
            metOpacitySpin_->setValue(95);
            metBgOpacitySpin_->setValue(82);
            metHandleSizeSpin_->setValue(5);
        }
        if (!scoped || sectionAnchor_ == metUnitCombo_) {
            metUnitCombo_->setCurrentIndex(0);
            metDecimalsSpin_->setValue(2);
            metShowStatsCheck_->setChecked(true);
        }
        if (!scoped || sectionAnchor_ == metSpacingSpin_) {
            metSpacingSpin_->setValue(0.0);
        }
        if (!scoped || sectionAnchor_ == metEdgeEnabledCheck_) {
            metEdgeEnabledCheck_->setChecked(true);
            metEdgeModeCombo_->setCurrentIndex(0);
            metEdgeBandSpin_->setValue(5);
            metEdgeSigmaSpin_->setValue(1.5);
            metEdgeThreshSpin_->setValue(0.25);
            metEdgePolarityCombo_->setCurrentIndex(0);
        }
        if (!scoped || sectionAnchor_ == chDefaultOnCheck_) {
            chDefaultOnCheck_->setChecked(false);
            setColorButtonHex(chColorBtn_, QStringLiteral("#00E5A0"));
            chLineWidthSpin_->setValue(1);
            chLineStyleCombo_->setCurrentIndex(1);
            chOpacitySpin_->setValue(85);
            chCenterGapSpin_->setValue(8);
            chShowCoordsCheck_->setChecked(true);
        }
        break;
    }
    case 5:
        if (commands_) {
            for (const auto &cmd : commands_->commands()) {
                if (shortcutCategory_.isEmpty() || shortcutCategory_ == cmd.page + QStringLiteral(" / ") + cmd.group)
                    pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
            }
            populateShortcutsTable(shortcutSearchEdit_->text());
        }

        break;
    case 6:
        notificationsCheck_->setChecked(true);
        soundCheck_->setChecked(false);
        break;
    case 7:
        logLevelCombo_->setCurrentIndex(logLevelCombo_->findData(static_cast<int>(logging::Level::Info)));
        retentionCombo_->setCurrentIndex(retentionCombo_->findData(30));
        break;
    default: {
        const AppSettings::AcquisitionDefaults defaults;
        const int row = nav_->currentRow();
        if (row == pluginsPageIndex_ + 1) deviceRefresh_->setChecked(defaults.autoRefreshDevicePanels);
        if (row == pluginsPageIndex_ + 2) {
            scanFlow_->setCurrentIndex(defaults.scanFlow);
            scanSamples_->setValue(defaults.samples);
            scanAverage_->setValue(defaults.averageFrames);
            scanDiscard_->setValue(defaults.discardFrames);
        }
        if (row == pluginsPageIndex_ + 3) {
            aeosMode_->setCurrentIndex(defaults.aeosMode);
            aeosSearch_->setCurrentIndex(defaults.aeosSearch);
            aeosBudget_->setValue(defaults.aeosBudgetSeconds);
            aeosProfile_->setCurrentIndex(0);
        }
        if (algorithmsPageIndex_ >= 0 && row == algorithmsPageIndex_ && algorithms_->currentIndex() >= 0)
            algorithmBindings_.at(algorithms_->currentIndex())(true);
        break;
    }
    }
}

bool SettingsDialog::saveToSettings() {
    auto &s = AppSettings::instance();
    const auto validateDirectory = [this](QLineEdit *edit) {
        const QString path = edit->text().trimmed();
        if (path.isEmpty()) return true;
        if (QDir(path).exists()) return true;
        QMessageBox::warning(
            this,
            QCoreApplication::translate("CtStudio", "Directory Unavailable"),
            QCoreApplication::translate("CtStudio", "Directory does not exist: %1").arg(path));
        edit->setFocus();
        return false;
    };
    if (!validateDirectory(imageDirectoryEdit_) || !validateDirectory(exportDirectoryEdit_) ||
        !validateDirectory(calibrationDirectory_))
        return false;
    if (commands_) {
        const QStringList conflicts = detectShortcutConflicts();
        if (!conflicts.isEmpty()) {
            if (shortcutConflictLabel_) {
                shortcutConflictLabel_->setVisible(true);
                shortcutConflictLabel_->setText(
                    QCoreApplication::translate("CtStudio", "Shortcut conflict, cannot save: %1")
                        .arg(conflicts.join(QStringLiteral("; "))));
            }
            if (nav_ && shortcutsPageIndex_ >= 0) {
                nav_->setCurrentRow(shortcutsPageIndex_);
            }
            if (isVisible()) {
                QMessageBox::warning(
                    this,
                    QCoreApplication::translate("CtStudio", "Shortcut Conflict"),
                    QCoreApplication::translate("CtStudio", "Shortcut conflicts or overlaps with reserved shortcuts. Please adjust before saving:\n\n%1")
                        .arg(conflicts.join(QStringLiteral("\n"))));
            }
            return false;
        }
    }
    // N9 transactional guard: verify capture folders BEFORE committing detector image profile or settings.
    ct::acq::CaptureOptions capture{captureDirectory_->text().trimmed(),
        captureDr_->currentData().toString(), captureCt_->currentData().toString()};
    capture.cacheGiB = captureCache_->value();
    if (capture.root != s.captureOptions().root && !capture.prepare()) {
        QMessageBox::warning(this, windowTitle(), QCoreApplication::translate("CtStudio", "Cannot create acquisition folders"));
        return false;
    }
    if (imagePage_ && !imagePage_->apply()) return false;
    s.setRestoreLayoutOnStartup(restoreLayoutCheck_->isChecked());
    s.setAutoSaveLayoutOnClose(autoSaveLayoutCheck_->isChecked());
    s.setMaximizeOnStartup(maximizeCheck_->isChecked());
    s.setCloseAction(static_cast<AppSettings::CloseAction>(closeActionCombo_->currentData().toInt()));
    saveAcquisitionDefaults();
    s.setCalibrationDirectory(calibrationDirectory_->text().trimmed());
    s.setFrameAverageMode(averageMode_->currentIndex());
    s.setLastRawWidth(rawWidth_->value());
    s.setLastRawHeight(rawHeight_->value());
    s.setLastRawHeaderBytes(rawHeader_->value());
    s.setLastRawPixelType(rawType_->currentIndex());
    s.setLastRawBigEndian(rawEndian_->isChecked());
    for (const auto &binding : algorithmBindings_) binding(false);
    s.setTrayMinimizeNotice(trayNoticeCheck_->isChecked());
    s.setConfirmCloseMultipleImages(confirmMultipleCheck_->isChecked());
    s.setConfirmExit(confirmExitCheck_->isChecked());
    s.setFitNewImageWindow(fitNewImageCheck_->isChecked());
    s.setThemeMode(static_cast<AppSettings::ThemeMode>(themeCombo_->currentData().toInt()));
    s.setFontScale(fontScaleCombo_->currentData().toInt());
    s.setInterfaceDensity(densityCombo_->currentData().toInt());
    if (languageCombo_) s.setLanguage(languageCombo_->currentData().toString());
    s.setHighContrast(contrastCheck_->isChecked());
    if (reducedMotionCheck_) s.setReducedMotion(reducedMotionCheck_->isChecked());
    s.setLastImageDirectory(imageDirectoryEdit_->text().trimmed());
    ct::acq::ImageSaveService::instance().configure(capture.cacheGiB);
    s.setCaptureOptions(capture);
    s.setExportDirectory(exportDirectoryEdit_->text().trimmed());
    s.setExportFormat(exportFormatCombo_->currentData().toString());
    s.setExportContent(exportContentCombo_->currentData().toInt());
    s.setShowPixelProbe(pixelProbeCheck_->isChecked());

    s.setDefaultApplyOnRaw(procApplyRawCheck_->isChecked());
    s.setAutoWlLowPercent(procAutoWlLowSpin_->value());
    s.setAutoWlHighPercent(procAutoWlHighSpin_->value());
    s.setDefaultGamma(procDefaultGammaSpin_->value());
    s.setHistogramBins(procHistBinsCombo_->currentData().toInt());
    s.setFilterLivePreview(procLivePreviewCheck_->isChecked());
    s.setDefectOverlayColor(procDefectColorBtn_->property("colorHex").toString());
    s.setDefectOverlayOpacity(procDefectOpacitySpin_->value());
    s.setFftLogScaleDefault(procFftLogCheck_->isChecked());
    s.setMultiImageAlignMode(procAlignModeCombo_->currentData().toInt());

    s.setMeasurementColor(metColorBtn_->property("colorHex").toString());
    s.setMeasurementSelectedColor(metSelColorBtn_->property("colorHex").toString());
    s.setMeasurementTextColor(metTextColorBtn_->property("colorHex").toString());
    s.setMeasurementLabelBgColor(metBgColorBtn_->property("colorHex").toString());
    s.setMeasurementLineWidth(metLineWidthSpin_->value());
    s.setMeasurementFontSize(metFontSizeSpin_->value());
    s.setMeasurementOpacity(metOpacitySpin_->value());
    s.setMeasurementLabelBgOpacity(metBgOpacitySpin_->value());
    s.setMeasurementHandleSize(metHandleSizeSpin_->value());
    s.setMeasurementUnit(metUnitCombo_->currentData().toInt());
    s.setMeasurementDecimals(metDecimalsSpin_->value());
    s.setMeasurementShowStats(metShowStatsCheck_->isChecked());
    s.setDefaultPixelSpacingMm(metSpacingSpin_->value());
    s.setEdgeDetectEnabled(metEdgeEnabledCheck_->isChecked());
    s.setEdgeDetectMode(metEdgeModeCombo_->currentData().toInt());
    s.setEdgeDetectBandWidth(metEdgeBandSpin_->value());
    s.setEdgeDetectSmoothSigma(metEdgeSigmaSpin_->value());
    s.setEdgeDetectThresholdRatio(metEdgeThreshSpin_->value());
    s.setEdgeDetectPolarity(metEdgePolarityCombo_->currentData().toInt());

    s.setCrosshairEnabledByDefault(chDefaultOnCheck_->isChecked());
    s.setCrosshairColor(chColorBtn_->property("colorHex").toString());
    s.setCrosshairLineWidth(chLineWidthSpin_->value());
    s.setCrosshairLineStyle(chLineStyleCombo_->currentData().toInt());
    s.setCrosshairOpacity(chOpacitySpin_->value());
    s.setCrosshairCenterGap(chCenterGapSpin_->value());
    s.setCrosshairShowCoords(chShowCoordsCheck_->isChecked());

    if (commands_) {
        QJsonObject scObj;
        for (const auto &cmd : commands_->commands()) {
            if (commands_->isShortcutLocked(cmd.id)) {
                commands_->setShortcut(cmd.id, cmd.defaultShortcut);
                continue;
            }
            const QKeySequence seq = pendingShortcuts_.value(cmd.id, cmd.action ? cmd.action->shortcut() : QKeySequence());
            if (!commands_->setShortcut(cmd.id, seq)) {
                return false;
            }
            if (seq != cmd.defaultShortcut) {
                scObj.insert(cmd.id, seq.toString(QKeySequence::PortableText));
            }
        }
        s.setCustomShortcutsJson(QString::fromUtf8(QJsonDocument(scObj).toJson(QJsonDocument::Compact)));
    }

    s.setNotificationsEnabled(notificationsCheck_->isChecked());
    s.setNotificationSound(soundCheck_->isChecked());
    s.setMinimumLogLevel(logLevelCombo_->currentData().toInt());
    s.setLogRetentionDays(retentionCombo_->currentData().toInt());
    if (runtime_ && runtime_->auth().hasPermission(security::Permission::ManageSecurityPolicy) &&
        rbacMaxFailSpin_ && rbacLockoutSecSpin_ && rbacIdleTimeoutSpin_) {
        security::SecurityPolicy pol;
        pol.maxFailedAttempts = rbacMaxFailSpin_->value();
        pol.lockoutSeconds = rbacLockoutSecSpin_->value();
        pol.idleTimeoutSeconds = rbacIdleTimeoutSpin_->value();
        (void)runtime_->auth().setSecurityPolicy(pol);
    }
    if (runtime_ && rbacStartupRoleCombo_ &&
        !runtime_->auth().isLocked() &&
        runtime_->auth().currentRole() == acq::UserRole::Admin) {
        s.setDefaultStartupRole(rbacStartupRoleCombo_->currentData().toInt());
    }
    s.save();
    appearanceDirty_ = false;
    originalThemeMode_ = static_cast<int>(s.themeMode());
    originalFontScale_ = s.fontScale();
    originalDensity_ = s.interfaceDensity();
    originalContrast_ = s.highContrast();
    if (onApplied) onApplied();
    theme::applyAppearance(static_cast<int>(s.themeMode()));
    return true;
}

void SettingsDialog::setColorButtonHex(QPushButton *btn, const QString &hex) {
    if (!btn) return;
    if (auto *swatch = qobject_cast<ui::ColorSwatchButton *>(btn)) {
        swatch->setColorHex(hex);
        return;
    }
    const QColor c(hex);
    const QString safe = c.isValid() ? c.name().toUpper() : QStringLiteral("#3CE1FF");
    btn->setProperty("colorHex", safe);
    btn->setText(safe);
}

QStringList SettingsDialog::detectShortcutConflicts() const {
    QStringList conflicts;
    if (!commands_) return conflicts;

    struct Entry {
        QString id;
        QString title;
        QKeySequence seq;
        QKeySequence defaultSeq;
        bool locked = false;
    };
    QVector<Entry> entries;
    const auto allCmds = commands_->commands();
    entries.reserve(allCmds.size());
    for (const auto &cmd : allCmds) {
        if (!cmd.action) continue;
        const bool locked = commands_->isShortcutLocked(cmd.id);
        const QKeySequence seq = locked
                                     ? cmd.defaultShortcut
                                     : pendingShortcuts_.value(cmd.id, cmd.action->shortcut());
        if (locked && pendingShortcuts_.contains(cmd.id) &&
            pendingShortcuts_.value(cmd.id) != cmd.defaultShortcut) {
            conflicts.append(QStringLiteral("%1 为保留快捷键 (%2)，不可修改或清空")
                                 .arg(cmd.action->text(),
                                      cmd.defaultShortcut.toString(QKeySequence::PortableText)));
        }
        entries.append({cmd.id, cmd.action->text(), seq, cmd.defaultShortcut, locked});
    }

    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].seq.isEmpty()) continue;
        for (int j = i + 1; j < entries.size(); ++j) {
            if (entries[j].seq.isEmpty()) continue;
            if (!workbench::CommandRegistry::shortcutsConflict(entries[i].seq, entries[j].seq)) {
                continue;
            }
            const QString s1 = entries[i].seq.toString(QKeySequence::PortableText);
            const QString s2 = entries[j].seq.toString(QKeySequence::PortableText);
            if (entries[i].locked || entries[j].locked) {
                const auto &lockedEntry = entries[i].locked ? entries[i] : entries[j];
                const auto &otherEntry = entries[i].locked ? entries[j] : entries[i];
                conflicts.append(QStringLiteral("%1 与保留快捷键 %2 冲突（%3 / %4）")
                                     .arg(otherEntry.seq.toString(QKeySequence::PortableText),
                                          lockedEntry.seq.toString(QKeySequence::PortableText),
                                          otherEntry.title, lockedEntry.title));
            } else if (s1 == s2) {
                conflicts.append(QStringLiteral("%1（%2 / %3）")
                                     .arg(s1, entries[i].title, entries[j].title));
            } else {
                conflicts.append(QStringLiteral("前缀冲突 %1 / %2（%3 / %4）")
                                     .arg(s1, s2, entries[i].title, entries[j].title));
            }
        }
    }
    return conflicts;
}

void SettingsDialog::refreshShortcutConflictBanner() {
    if (!shortcutConflictLabel_) return;
    const QStringList conflicts = detectShortcutConflicts();
    shortcutConflictLabel_->setVisible(!conflicts.isEmpty());
    if (!conflicts.isEmpty()) {
        shortcutConflictLabel_->setText(
            QCoreApplication::translate("CtStudio", "Shortcut conflict: %1")
                .arg(conflicts.join(QStringLiteral("; "))));
    } else {
        shortcutConflictLabel_->clear();
    }
}

void SettingsDialog::populateShortcutsTable(const QString &filter) {
    if (!shortcutTable_) return;
    shortcutTable_->setRowCount(0);
    if (!commands_) {
        shortcutTable_->setRowCount(1);
        shortcutTable_->setItem(
            0, 1,
            new QTableWidgetItem(QCoreApplication::translate("CtStudio", "Not connected to command registry")));
        return;
    }
    const QString needle = filter.trimmed().toLower();

    for (const auto &cmd : commands_->commands()) {
        if (!cmd.action) continue;
        const bool locked = commands_->isShortcutLocked(cmd.id);
        if (locked) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        const QString title = cmd.action->text();
        const QString cat = cmd.page + QStringLiteral(" / ") + cmd.group;
        if (!shortcutCategory_.isEmpty() && cat != shortcutCategory_) continue;
        if (!needle.isEmpty() && !title.toLower().contains(needle) &&
            !cat.toLower().contains(needle) && !cmd.id.toLower().contains(needle)) {
            continue;
        }
        const int row = shortcutTable_->rowCount();
        shortcutTable_->insertRow(row);
        auto *catItem = new QTableWidgetItem(cat);
        catItem->setFlags(catItem->flags() & ~Qt::ItemIsEditable);
        auto *titleItem = new QTableWidgetItem(title);
        titleItem->setFlags(titleItem->flags() & ~Qt::ItemIsEditable);
        if (locked) {
            titleItem->setToolTip(QStringLiteral("保留快捷键，不可修改或清空"));
        }
        shortcutTable_->setItem(row, 0, catItem);
        shortcutTable_->setItem(row, 1, titleItem);

        auto *edit = new QKeySequenceEdit(
            locked ? cmd.defaultShortcut : pendingShortcuts_.value(cmd.id), shortcutTable_);
        edit->setObjectName(QStringLiteral("ShortcutEdit_") + cmd.id);
        edit->setMaximumSequenceLength(2);
        if (auto *le = edit->findChild<QLineEdit *>()) {
            le->setPlaceholderText(QStringLiteral("按下组合键…"));
        }
        const QString cmdId = cmd.id;
        if (locked) {
            edit->setEnabled(false);
            edit->setToolTip(QStringLiteral("保留快捷键，不可修改或清空"));
        } else {
            connect(edit, &QKeySequenceEdit::keySequenceChanged, this,
                    [this, cmdId](const QKeySequence &seq) {
                        pendingShortcuts_.insert(cmdId, seq);
                        refreshShortcutConflictBanner();
                    });
        }
        shortcutTable_->setCellWidget(row, 2, edit);

        auto *clearBtn = new QPushButton(locked ? QCoreApplication::translate("CtStudio", "Locked")
                                                : QCoreApplication::translate("CtStudio", "Clear"),
                                         shortcutTable_);
        clearBtn->setObjectName(QStringLiteral("ShortcutClear_") + cmd.id);
        clearBtn->setProperty("variant", QStringLiteral("secondary"));
        clearBtn->setProperty("sizeVariant", QStringLiteral("compact"));
        ui::repolishWidget(clearBtn);
        if (locked) {
            clearBtn->setEnabled(false);
            clearBtn->setToolTip(QStringLiteral("保留快捷键，不可修改或清空"));
        } else {
            connect(clearBtn, &QPushButton::clicked, this, [this, cmdId, edit]() {
                edit->clear();
                pendingShortcuts_.insert(cmdId, QKeySequence());
                refreshShortcutConflictBanner();
            });
        }
        shortcutTable_->setCellWidget(row, 3, clearBtn);
    }
    refreshShortcutConflictBanner();
}

void SettingsDialog::reject() {
    if (appearanceDirty_) {
        auto &s = AppSettings::instance();
        s.setFontScale(originalFontScale_);
        s.setInterfaceDensity(originalDensity_);
        s.setHighContrast(originalContrast_);
        theme::applyAppearance(originalThemeMode_);
    }
    QDialog::reject();
}

bool SettingsDialog::exportDiagnosticBundleInteractive(
    QWidget *parent, acq::AcquisitionRuntime *runtime, QString *savedZipPath) {
    const QString defaultName = QDir::home().filePath(
        QStringLiteral("CTStudio-Diagnostics-%1.zip")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss"))));
    const QString zipPath = QFileDialog::getSaveFileName(
        parent,
        QStringLiteral("导出离线诊断包"),
        defaultName,
        QStringLiteral("ZIP 诊断包 (*.zip)"));
    if (zipPath.isEmpty()) return false;

    const auto &s = AppSettings::instance();
    const QString settingsSummary = QStringLiteral(
        "themeMode=%1, fontScale=%2, density=%3, logRetentionDays=%4")
        .arg(static_cast<int>(s.themeMode()))
        .arg(s.fontScale())
        .arg(s.interfaceDensity())
        .arg(s.logRetentionDays());

    QString stateJson;
    if (runtime) {
        stateJson = QStringLiteral("{\"activePair\":\"%1\",\"systemState\":\"%2\"}")
                        .arg(QString::fromStdString(acq::toString(runtime->devices().activePair())),
                             QString::fromStdString(acq::toString(runtime->devices().systemState())));
    }

    diag::DiagnosticBundleOptions opts;
    opts.outputZipPath = std::filesystem::path(zipPath.toStdWString());
    const auto logPath = logging::logFilePath();
    if (!logPath.empty()) {
        opts.logDirectory = logPath.parent_path();
    }
    opts.crashDumpDirectory = diag::crashDumpDirectory();
    opts.appVersion = QCoreApplication::applicationVersion();
    opts.extraSettingsSummary = settingsSummary;
    opts.systemStateJson = stateJson;
    opts.alarmAudit = runtime ? &runtime->alarms() : nullptr;

    const auto res = diag::exportDiagnosticBundle(opts);
    if (!res.ok) {
        QMessageBox::warning(
            parent,
            QStringLiteral("导出诊断包失败"),
            res.error.isEmpty() ? QStringLiteral("无法写入诊断压缩包。") : res.error);
        return false;
    }
    if (savedZipPath) *savedZipPath = zipPath;
    QMessageBox::information(
        parent,
        QStringLiteral("诊断包已导出"),
        QStringLiteral("已生成脱敏离线诊断包（%1 个条目）：\n%2")
            .arg(res.includedEntries.size())
            .arg(zipPath));
    return true;
}

void SettingsDialog::exportDiagnostics() {
    (void)exportDiagnosticBundleInteractive(this, runtime_);
}

} // namespace ct
