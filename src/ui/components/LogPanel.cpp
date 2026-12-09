#include "ui/components/LogPanel.h"
#include "AppSettings.h"
#include "ui/theme/ThemeManager.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFileInfo>
#include <QFont>
#include <QFontInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QUrl>
#include <QVBoxLayout>

namespace ct {
namespace {

QString levelText(ct::logging::Level level) {
    return QString::fromLatin1(ct::logging::levelName(level));
}

QString levelColor(ct::logging::Level level) {
    const auto t = theme::tokens();
    switch (level) {
    case ct::logging::Level::Warn: return t.warning.name();
    case ct::logging::Level::Error:
    case ct::logging::Level::Critical: return t.danger.name();
    case ct::logging::Level::Info: return t.text.name();
    default: return t.secondaryText.name();
    }
}

QString fromUtf8(const std::string &text) {
    return QString::fromUtf8(text.data(), static_cast<int>(text.size()));
}

} // namespace

LogPanel::LogPanel(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("LogPanel"));
    buildUi();
    connect(&theme::Events::instance(), &theme::Events::changed, this, [this]() {
        const int position = view_->verticalScrollBar()->value();
        const bool followTail = position >= view_->verticalScrollBar()->maximum() - 4;
        rebuildView();
        if (!followTail) view_->verticalScrollBar()->setValue(position);
    });
    connect(this, &LogPanel::entryArrived, this, &LogPanel::appendEntry,
            Qt::QueuedConnection);
    // Queued delivery decouples UI updates from spdlog sink execution.

    alive_ = std::make_shared<std::atomic_bool>(true);
    sinkId_ = ct::logging::addSink(
        [this, alive = alive_](const ct::logging::Entry &entry) {
            if (!*alive) {
                return;
            }
            emit entryArrived(static_cast<int>(entry.level),
                              fromUtf8(entry.timestamp),
                              fromUtf8(entry.category),
                              fromUtf8(entry.message));
        });
    ct::logging::info("log", "日志面板已连接 spdlog 管道");
}

LogPanel::~LogPanel() {
    if (alive_) {
        *alive_ = false;
    }
    ct::logging::removeSink(sinkId_);
}

void LogPanel::buildUi() {
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto *toolbar = new QWidget(this);
    toolbar->setObjectName(QStringLiteral("LogToolbar"));
    auto *row = new QHBoxLayout(toolbar);
    row->setContentsMargins(8, 4, 8, 4);
    row->setSpacing(8);

    auto *filterLabel = new QLabel(QCoreApplication::translate("CtStudio", "Level"), toolbar);
    filterLabel->setObjectName(QStringLiteral("ToolbarCaption"));
    levelCombo_ = new QComboBox(toolbar);
    levelCombo_->addItem(QCoreApplication::translate("CtStudio", "All"), static_cast<int>(ct::logging::Level::Trace));
    levelCombo_->addItem(QCoreApplication::translate("CtStudio", "Info & Above"), static_cast<int>(ct::logging::Level::Info));
    levelCombo_->addItem(QCoreApplication::translate("CtStudio", "Warning & Above"), static_cast<int>(ct::logging::Level::Warn));
    levelCombo_->addItem(QCoreApplication::translate("CtStudio", "Errors"), static_cast<int>(ct::logging::Level::Error));
    const auto initialLevel = static_cast<ct::logging::Level>(
        AppSettings::instance().minimumLogLevel());
    minimum_ = initialLevel;
    const int initialIdx = levelCombo_->findData(static_cast<int>(initialLevel));
    levelCombo_->setCurrentIndex(initialIdx >= 0 ? initialIdx : 1);
    levelCombo_->setMinimumWidth(120);

    auto *clearButton = new QPushButton(QCoreApplication::translate("CtStudio", "Clear View"), toolbar);
    clearButton->setProperty("variant", QStringLiteral("secondary"));
    auto *openButton = new QPushButton(QCoreApplication::translate("CtStudio", "Open Log Folder"), toolbar);
    openButton->setProperty("variant", QStringLiteral("secondary"));

    countLabel_ = new QLabel(toolbar);
    countLabel_->setObjectName(QStringLiteral("Secondary"));

    fileLabel_ = new QLabel(toolbar);
    fileLabel_->setObjectName(QStringLiteral("Secondary"));
    fileLabel_->setText(QStringLiteral("CTStudio.log"));
    fileLabel_->setToolTip(QString::fromStdWString(
        ct::logging::logFilePath().wstring()));

    row->addWidget(filterLabel);
    row->addWidget(levelCombo_);
    row->addWidget(clearButton);
    row->addWidget(openButton);
    row->addSpacing(8);
    row->addWidget(countLabel_);
    row->addStretch(1);
    row->addWidget(fileLabel_);
    layout->addWidget(toolbar);

    view_ = new QPlainTextEdit(this);
    view_->setObjectName(QStringLiteral("LogView"));
    view_->setReadOnly(true);
    view_->setLineWrapMode(QPlainTextEdit::NoWrap);
    view_->setMaximumBlockCount(3000);
    QFont font(QStringLiteral("Cascadia Mono"));
    if (!QFontInfo(font).exactMatch()) {
        font = QFont(QStringLiteral("Consolas"));
    }
    font.setPointSize(10);
    view_->setFont(font);
    layout->addWidget(view_, 1);

    connect(levelCombo_, &QComboBox::currentIndexChanged, this,
            [this](int) {
                minimum_ = static_cast<ct::logging::Level>(
                    levelCombo_->currentData().toInt());
                rebuildView();
            });
    connect(clearButton, &QPushButton::clicked, this,
            [this]() { clearEntries(); });
    connect(openButton, &QPushButton::clicked, this, []() {
        const auto path = ct::logging::logFilePath();
        if (!path.empty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(
                QString::fromStdWString(path.parent_path().wstring())));
        }
    });
}

void LogPanel::setMinimumLevel(ct::logging::Level level) {
    const int index = levelCombo_->findData(static_cast<int>(level));
    if (index >= 0) {
        levelCombo_->setCurrentIndex(index);
    } else {
        minimum_ = level;
        rebuildView();
    }
}

bool LogPanel::passesFilter(ct::logging::Level level) const {
    return static_cast<int>(level) >= static_cast<int>(minimum_);
}

void LogPanel::appendEntry(int level, const QString &timestamp,
                           const QString &category, const QString &message) {
    ct::logging::Entry entry;
    entry.level = static_cast<ct::logging::Level>(level);
    entry.timestamp = timestamp.toStdString();
    entry.category = category.toStdString();
    entry.message = message.toStdString();
    entries_.append(entry);
    if (entries_.size() > 3000) {
        entries_.remove(0, entries_.size() - 3000);
    }
    if (!passesFilter(entry.level)) {
        updateCountLabel();
        return;
    }
    const bool atBottom =
        view_->verticalScrollBar()->value() >=
        view_->verticalScrollBar()->maximum() - 4;
    const QString html =
        QStringLiteral("<span style=\"color:%6\">%1</span> "
                       "<span style=\"color:%2;font-weight:600\">%3</span> "
                       "<span style=\"color:%6\">[%4]</span> %5")
            .arg(timestamp.toHtmlEscaped(), levelColor(entry.level),
                 levelText(entry.level), category.toHtmlEscaped(),
                 message.toHtmlEscaped(), theme::tokens().secondaryText.name());
    view_->appendHtml(html);
    if (atBottom) {
        view_->verticalScrollBar()->setValue(
            view_->verticalScrollBar()->maximum());
    }
    updateCountLabel();
}

void LogPanel::clearEntries() {
    entries_.clear();
    view_->clear();
    updateCountLabel();
}

void LogPanel::rebuildView() {
    view_->clear();
    for (const auto &entry : entries_) {
        if (!passesFilter(entry.level)) {
            continue;
        }
        const QString html =
            QStringLiteral("<span style=\"color:%6\">%1</span> "
                           "<span style=\"color:%2;font-weight:600\">%3</span> "
                           "<span style=\"color:%6\">[%4]</span> %5")
                .arg(fromUtf8(entry.timestamp).toHtmlEscaped(), levelColor(entry.level),
                     levelText(entry.level), fromUtf8(entry.category).toHtmlEscaped(),
                     fromUtf8(entry.message).toHtmlEscaped(), theme::tokens().secondaryText.name());
        view_->appendHtml(html);
    }
    view_->verticalScrollBar()->setValue(
        view_->verticalScrollBar()->maximum());
    updateCountLabel();
}

void LogPanel::updateCountLabel() {
    if (countLabel_) {
        countLabel_->setText(QCoreApplication::translate("CtStudio", "Entries: %1").arg(entries_.size()));
    }
}

} // namespace ct
