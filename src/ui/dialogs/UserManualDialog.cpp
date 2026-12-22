#include "ui/dialogs/UserManualDialog.h"

#include "i18n/TranslatorLoader.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QFile>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QTextBrowser>
#include <QTextCursor>
#include <QTextDocument>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>

namespace ct {
namespace {

QColor blend(const QColor &foreground, const QColor &background, double alpha) {
    const double a = std::clamp(alpha, 0.0, 1.0);
    return QColor::fromRgbF(foreground.redF() * a + background.redF() * (1.0 - a),
                            foreground.greenF() * a + background.greenF() * (1.0 - a),
                            foreground.blueF() * a + background.blueF() * (1.0 - a));
}

} // namespace

UserManualDialog::UserManualDialog(QWidget *parent) : QDialog(parent) {
    setObjectName(QStringLiteral("UserManualDialog"));
    setWindowTitle(i18n::tr("CTStudio User Manual"));
    setModal(false);
    setMinimumSize(820, 560);
    const QRect available = screen() ? screen()->availableGeometry()
                                     : QGuiApplication::primaryScreen()->availableGeometry();
    resize(qMin(1180, available.width() - 60), qMin(780, available.height() - 60));
    buildUi();
    connect(&theme::Events::instance(), &theme::Events::changed, this,
            [this](bool) { reloadDocument(true); });
    reloadDocument(false);
}

void UserManualDialog::buildUi() {
    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *header = new QHBoxLayout;
    header->setSpacing(12);
    auto *title = new QLabel(i18n::tr("CTStudio User Manual"), this);
    title->setObjectName(QStringLiteral("SettingsPageTitle"));
    header->addWidget(title);
    header->addStretch(1);
    search_ = new QLineEdit(this);
    search_->setObjectName(QStringLiteral("SettingsSearch"));
    search_->setPlaceholderText(i18n::tr("Search the manual (press Enter for next match)"));
    search_->setClearButtonEnabled(true);
    search_->setFixedWidth(320);
    header->addWidget(search_);
    root->addLayout(header);

    auto *splitter = new QSplitter(Qt::Horizontal, this);
    splitter->setObjectName(QStringLiteral("UserManualSplitter"));
    splitter->setChildrenCollapsible(false);

    nav_ = new QListWidget(splitter);
    nav_->setObjectName(QStringLiteral("SettingsNav"));
    nav_->setIconSize(QSize(16, 16));
    nav_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    nav_->setTextElideMode(Qt::ElideNone);
    nav_->setMinimumWidth(190);
    nav_->setMaximumWidth(320);

    browser_ = new QTextBrowser(splitter);
    browser_->setObjectName(QStringLiteral("UserManualBrowser"));
    browser_->setOpenLinks(false);
    browser_->setOpenExternalLinks(false);
    browser_->setFrameShape(QFrame::NoFrame);
    browser_->document()->setDocumentMargin(16);
    splitter->addWidget(nav_);
    splitter->addWidget(browser_);
    splitter->setStretchFactor(0, 0);
    splitter->setStretchFactor(1, 1);
    splitter->setSizes({230, 900});
    root->addWidget(splitter, 1);

    auto *footer = new QHBoxLayout;
    footer->setSpacing(8);
    status_ = new QLabel(i18n::tr("Select a chapter on the left, or follow the cross-reference links in the text."), this);
    status_->setObjectName(QStringLiteral("PanelNote"));
    status_->setWordWrap(true);
    footer->addWidget(status_, 1);
    auto *close = new QPushButton(i18n::tr("Close"), this);
    close->setProperty("variant", QStringLiteral("secondary"));
    close->setAutoDefault(false);
    close->setDefault(false);
    footer->addWidget(close);
    root->addLayout(footer);

    connect(nav_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0) return;
        const auto *item = nav_->item(row);
        if (!item) return;
        const QString anchor = item->data(Qt::UserRole).toString();
        if (!anchor.isEmpty()) jumpToAnchor(anchor);
    });
    connect(browser_, &QTextBrowser::anchorClicked, this, [this](const QUrl &url) {
        const QString fragment = url.fragment();
        if (!url.isRelative() && !fragment.isEmpty() && url.scheme().isEmpty()) {
            jumpToAnchor(fragment);
            return;
        }
        if (fragment.startsWith(QLatin1Char('#')) || (url.scheme().isEmpty() && !fragment.isEmpty())) {
            jumpToAnchor(fragment);
        } else if (!url.scheme().isEmpty() && (url.scheme() == QStringLiteral("http") ||
                                               url.scheme() == QStringLiteral("https"))) {
            QDesktopServices::openUrl(url);
        }
    });
    connect(search_, &QLineEdit::returnPressed, this, &UserManualDialog::findNext);
    connect(search_, &QLineEdit::textChanged, this, [this](const QString &text) {
        if (text.trimmed().isEmpty()) {
            status_->setText(i18n::tr("Select a chapter on the left, or follow the cross-reference links in the text."));
        }
    });
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
}

QString UserManualDialog::themedHtml(QString *error) const {
    QFile file(QStringLiteral(":/ct/manual/ctstudio_user_manual_zh_CN.html"));
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = i18n::tr("Unable to open the user manual: %1").arg(file.errorString());
        return {};
    }
    QString html = QString::fromUtf8(file.readAll());
    if (html.trimmed().isEmpty()) {
        if (error)
            *error = i18n::tr("The embedded user manual is empty.");
        return {};
    }

    const auto &tokens = theme::tokens();
    const QColor background = tokens.surface;
    const QString tableHead = blend(tokens.accent, background, 0.18).name();
    const QString noteBg = blend(tokens.accent, background, 0.10).name();
    const QString warnBg = blend(tokens.warning, background, 0.20).name();
    html.replace(QStringLiteral("@TEXT@"), tokens.text.name());
    html.replace(QStringLiteral("@BG@"), background.name());
    html.replace(QStringLiteral("@ACCENT@"), tokens.accent.name());
    html.replace(QStringLiteral("@LINK@"), tokens.accent.name());
    html.replace(QStringLiteral("@TABLE_HEAD@"), tableHead);
    html.replace(QStringLiteral("@NOTE_BG@"), noteBg);
    html.replace(QStringLiteral("@WARN_BG@"), warnBg);
    html.replace(QStringLiteral("@BORDER@"), tokens.border.name());
    html.replace(QStringLiteral("@CODE_BG@"), tokens.background.name());
    html.replace(QStringLiteral("@CODE_TEXT@"), tokens.text.name());
    return html;
}

void UserManualDialog::reloadDocument(bool keepPosition) {
    const int scrollPosition = keepPosition ? browser_->verticalScrollBar()->value() : 0;
    QString error;
    const QString html = themedHtml(&error);
    if (html.isEmpty()) {
        browser_->setPlainText(error);
        return;
    }
    loadedHtml_ = html;
    browser_->setHtml(html);
    browser_->document()->setDocumentMargin(16);
    if (keepPosition) browser_->verticalScrollBar()->setValue(scrollPosition);
    buildChapters();
}

void UserManualDialog::buildChapters() {
    static const QRegularExpression chapterPattern(
        QStringLiteral("<h2[^>]*>\\s*<a name=\"([^\"]+)\"[^>]*></a>\\s*(.*?)</h2>"),
        QRegularExpression::DotMatchesEverythingOption);
    const QString previousAnchor = nav_->currentItem()
        ? nav_->currentItem()->data(Qt::UserRole).toString() : QString();
    const QIcon icon = IconManager::instance().icon(QStringLiteral("document_bullet_list"), 16);
    const QSignalBlocker blocker(nav_);
    nav_->clear();
    auto matches = chapterPattern.globalMatch(loadedHtml_);
    while (matches.hasNext()) {
        const auto match = matches.next();
        QString title = match.captured(2);
        title.remove(QRegularExpression(QStringLiteral("<[^>]*>")));
        title.replace(QStringLiteral("&amp;"), QStringLiteral("&"));
        title.replace(QStringLiteral("&lt;"), QStringLiteral("<"));
        title.replace(QStringLiteral("&gt;"), QStringLiteral(">"));
        title.replace(QStringLiteral("&nbsp;"), QStringLiteral(" "));
        title = title.trimmed();
        if (title.isEmpty()) continue;
        auto *item = new QListWidgetItem(icon, title, nav_);
        item->setData(Qt::UserRole, match.captured(1));
    }
    if (!sizesInitialized_) {
        sizesInitialized_ = true;
        int widest = 320;
        for (int row = 0; row < nav_->count(); ++row) {
            widest = std::max(widest, nav_->fontMetrics().horizontalAdvance(nav_->item(row)->text()) + 56);
        }
        const int navWidth = std::min(widest, 360);
        nav_->setMinimumWidth(navWidth);
        if (auto *splitter = qobject_cast<QSplitter *>(nav_->parentWidget())) {
            auto sizes = splitter->sizes();
            if (sizes.size() == 2) {
                const int total = sizes[0] + sizes[1];
                sizes[0] = std::min(navWidth, std::max(180, total - 420));
                sizes[1] = std::max(320, total - sizes[0]);
                splitter->setSizes(sizes);
            }
        }
    }
    int selectRow = 0;
    for (int row = 0; row < nav_->count(); ++row) {
        if (nav_->item(row)->data(Qt::UserRole).toString() == previousAnchor) {
            selectRow = row;
            break;
        }
    }
    if (nav_->count() > 0) nav_->setCurrentRow(selectRow);
    nav_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    if (auto *hbar = nav_->horizontalScrollBar()) hbar->hide();
}

void UserManualDialog::jumpToAnchor(const QString &anchor) {
    if (anchor.isEmpty()) return;
    browser_->scrollToAnchor(anchor);
    for (int row = 0; row < nav_->count(); ++row) {
        if (nav_->item(row)->data(Qt::UserRole).toString() == anchor) {
            if (nav_->currentRow() != row) {
                const QSignalBlocker blocker(nav_);
                nav_->setCurrentRow(row);
            }
            break;
        }
    }
}

void UserManualDialog::findNext() {
    const QString needle = search_->text().trimmed();
    if (needle.isEmpty()) return;
    if (!browser_->find(needle)) {
        QTextCursor cursor = browser_->textCursor();
        cursor.movePosition(QTextCursor::Start);
        browser_->setTextCursor(cursor);
        if (!browser_->find(needle)) {
            status_->setText(i18n::tr("No matching text found."));
            return;
        }
    }
    status_->setText(i18n::tr("Match: %1").arg(needle));
}

void UserManualDialog::showManual(QWidget *parent) {
    static QPointer<UserManualDialog> activeDialog;
    if (activeDialog) {
        if (activeDialog->isMinimized()) activeDialog->showNormal();
        activeDialog->show();
        activeDialog->raise();
        activeDialog->activateWindow();
        return;
    }
    auto *dialog = new UserManualDialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    activeDialog = dialog;
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

} // namespace ct
