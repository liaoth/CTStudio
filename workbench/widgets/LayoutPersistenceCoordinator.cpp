#include "WorkbenchShellImpl.h"

namespace workbench {

QString WorkbenchShell::layoutFilePath() const {
    return QDir(d_->settings.storageDirectory()).filePath(
        QStringLiteral("layout.json"));
}

namespace {

struct AdsXmlNode {
    QString name;
    QList<QPair<QString, QString>> attrs;
    QString text;
    QList<AdsXmlNode> children;

    QString attr(const QString &key) const {
        for (const auto &kv : attrs) {
            if (kv.first == key) return kv.second;
        }
        return {};
    }
    void setAttr(const QString &key, const QString &val) {
        for (auto &kv : attrs) {
            if (kv.first == key) {
                kv.second = val;
                return;
            }
        }
        attrs.append({key, val});
    }
};

bool parseAdsXmlNode(QXmlStreamReader &reader, AdsXmlNode *out) {
    out->name = reader.name().toString();
    for (const auto &a : reader.attributes()) {
        out->attrs.append({a.name().toString(), a.value().toString()});
    }
    while (!reader.atEnd()) {
        const auto tok = reader.readNext();
        if (tok == QXmlStreamReader::StartElement) {
            AdsXmlNode child;
            if (!parseAdsXmlNode(reader, &child)) return false;
            out->children.append(std::move(child));
        } else if (tok == QXmlStreamReader::Characters) {
            out->text += reader.text().toString();
        } else if (tok == QXmlStreamReader::EndElement) {
            return true;
        }
    }
    return !reader.hasError();
}

bool pruneAdsNode(AdsXmlNode &node, const QSet<QString> &keepIds) {
    if (node.name == QStringLiteral("Widget")) {
        return keepIds.contains(node.attr(QStringLiteral("Name")));
    }
    if (node.name == QStringLiteral("Area")) {
        QList<AdsXmlNode> kept;
        QStringList keptWidgetNames;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Widget")) {
                    keptWidgetNames.append(ch.attr(QStringLiteral("Name")));
                }
                kept.append(std::move(ch));
            }
        }
        if (keptWidgetNames.isEmpty()) return false;
        node.children = std::move(kept);
        node.setAttr(QStringLiteral("Tabs"), QString::number(keptWidgetNames.size()));
        const QString cur = node.attr(QStringLiteral("Current"));
        if (!keptWidgetNames.contains(cur)) {
            node.setAttr(QStringLiteral("Current"), keptWidgetNames.first());
        }
        return true;
    }
    if (node.name == QStringLiteral("SideBar")) {
        QList<AdsXmlNode> kept;
        int tabCount = 0;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Widget")) ++tabCount;
                kept.append(std::move(ch));
            }
        }
        if (tabCount == 0) return false;
        node.children = std::move(kept);
        node.setAttr(QStringLiteral("Tabs"), QString::number(tabCount));
        return true;
    }
    if (node.name == QStringLiteral("Splitter")) {
        QStringList origSizes;
        bool hasSizesNode = false;
        for (const auto &ch : node.children) {
            if (ch.name == QStringLiteral("Sizes")) {
                hasSizesNode = true;
                origSizes = ch.text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                break;
            }
        }
        QList<AdsXmlNode> kept;
        QStringList keptSizes;
        int nonSizeIdx = 0;
        for (auto &ch : node.children) {
            if (ch.name == QStringLiteral("Sizes")) continue;
            const int curIdx = nonSizeIdx++;
            if (pruneAdsNode(ch, keepIds)) {
                kept.append(std::move(ch));
                if (curIdx < origSizes.size()) {
                    keptSizes.append(origSizes[curIdx]);
                }
            }
        }
        if (kept.isEmpty()) return false;
        node.setAttr(QStringLiteral("Count"), QString::number(kept.size()));
        if (hasSizesNode) {
            AdsXmlNode sizesNode;
            sizesNode.name = QStringLiteral("Sizes");
            if (!keptSizes.isEmpty()) {
                sizesNode.text = keptSizes.join(QLatin1Char(' ')) + QLatin1Char(' ');
            }
            kept.append(std::move(sizesNode));
        }
        node.children = std::move(kept);
        return true;
    }
    if (node.name == QStringLiteral("Container")) {
        QList<AdsXmlNode> kept;
        int structuralCount = 0;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Splitter") ||
                    ch.name == QStringLiteral("Area") ||
                    ch.name == QStringLiteral("SideBar")) {
                    ++structuralCount;
                }
                kept.append(std::move(ch));
            }
        }
        const bool isFloating = (node.attr(QStringLiteral("Floating")) == QStringLiteral("1"));
        if (isFloating && structuralCount == 0) return false;
        node.children = std::move(kept);
        return true;
    }
    if (node.name == QStringLiteral("QtAdvancedDockingSystem")) {
        QList<AdsXmlNode> kept;
        int containerCount = 0;
        for (auto &ch : node.children) {
            if (pruneAdsNode(ch, keepIds)) {
                if (ch.name == QStringLiteral("Container")) ++containerCount;
                kept.append(std::move(ch));
            }
        }
        node.children = std::move(kept);
        node.setAttr(QStringLiteral("Containers"), QString::number(containerCount));
        return true;
    }
    QList<AdsXmlNode> kept;
    for (auto &ch : node.children) {
        if (pruneAdsNode(ch, keepIds)) kept.append(std::move(ch));
    }
    node.children = std::move(kept);
    return true;
}

void writeAdsXmlNode(QXmlStreamWriter &writer, const AdsXmlNode &node) {
    writer.writeStartElement(node.name);
    for (const auto &kv : node.attrs) {
        writer.writeAttribute(kv.first, kv.second);
    }
    if (!node.text.isEmpty() && node.children.isEmpty()) {
        writer.writeCharacters(node.text);
    }
    for (const auto &ch : node.children) {
        writeAdsXmlNode(writer, ch);
    }
    writer.writeEndElement();
}

QByteArray pruneAdsXmlState(const QByteArray &rawState, const QSet<QString> &keepIds) {
    if (rawState.isEmpty()) return rawState;
    const bool isPlainXml = rawState.startsWith("<?xml");
    QByteArray xml;
    if (isPlainXml) {
        xml = rawState;
    } else {
        if (rawState.size() < 4) return rawState;
        const quint32 declared = qFromBigEndian<quint32>(
            reinterpret_cast<const uchar *>(rawState.constData()));
        if (declared == 0 || declared > 16U * 1024U * 1024U) return rawState;
        xml = qUncompress(rawState);
    }
    if (xml.isEmpty()) return rawState;
    QXmlStreamReader reader(xml);
    if (!reader.readNextStartElement() || reader.name() != u"QtAdvancedDockingSystem") {
        return rawState;
    }
    AdsXmlNode rootNode;
    if (!parseAdsXmlNode(reader, &rootNode)) return rawState;
    pruneAdsNode(rootNode, keepIds);
    QByteArray outXml;
    QXmlStreamWriter writer(&outXml);
    writer.writeStartDocument();
    writeAdsXmlNode(writer, rootNode);
    writer.writeEndDocument();
    return isPlainXml ? outXml : qCompress(outXml);
}

} // namespace

bool WorkbenchShell::saveLayout(QString *error) const {
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    QJsonArray documents;
    QSet<QString> persistedIds;
    QString firstPersistedId;
    bool skippedAny = false;
    for (const auto &document : d_->documents) {
        if (!document.dock || !document.content) continue;
        const auto type = d_->types.value(document.typeId);
        if (type.canPersist && !type.canPersist(document.content.data())) {
            skippedAny = true;
            continue;
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("id"), document.id);
        entry.insert(QStringLiteral("type"), document.typeId);
        entry.insert(QStringLiteral("title"), document.dock->windowTitle());
        entry.insert(QStringLiteral("state"),
                     type.save ? type.save(document.content.data()) : QJsonObject{});
        documents.append(entry);
        persistedIds.insert(document.id);
        if (firstPersistedId.isEmpty()) firstPersistedId = document.id;
    }
    root.insert(QStringLiteral("documents"), documents);
    const QString activeId = activeDocumentId();
    root.insert(QStringLiteral("activeDocument"),
                persistedIds.contains(activeId) ? activeId : firstPersistedId);
    QJsonArray pinned;
    for (const auto &id : d_->pinnedOrder)
        if (persistedIds.contains(id)) pinned.append(id);
    root.insert(QStringLiteral("pinned"), pinned);
    root.insert(QStringLiteral("outer"),
                QString::fromLatin1(d_->outer->saveState().toBase64()));
    QByteArray innerState = isDocumentFocused() ? d_->focusDockState : d_->inner->saveState();
    if (skippedAny) {
        innerState = pruneAdsXmlState(innerState, persistedIds);
    }
    root.insert(QStringLiteral("inner"),
                QString::fromLatin1(innerState.toBase64()));
    QSaveFile file(layoutFilePath());
    if (!file.open(QIODevice::WriteOnly) ||
        file.write(QJsonDocument(root).toJson()) < 0 || !file.commit()) {
        if (error) *error = file.errorString();
        return false;
    }
    return true;
}

void WorkbenchShell::restoreLayout(std::function<void(bool ok, const QString &error)> done) {
    auto fail = [&done](const QString &msg) {
        if (done) done(false, msg);
    };
    QFile file(layoutFilePath());
    if (!file.open(QIODevice::ReadOnly)) {
        fail(file.errorString());
        return;
    }
    QJsonParseError parseError;
    const auto json = QJsonDocument::fromJson(file.readAll(), &parseError);
    const auto root = json.object();
    if (parseError.error != QJsonParseError::NoError ||
        root.value(QStringLiteral("version")).toInt() != 1 ||
        !root.value(QStringLiteral("documents")).isArray()) {
        fail(QStringLiteral("Invalid workbench layout"));
        return;
    }
    const auto entries = root.value(QStringLiteral("documents")).toArray();
    const auto savedPins = root.value(QStringLiteral("pinned")).toArray();
    QSet<QString> ids;
    for (const auto &value : entries) {
        if (!value.isObject()) {
            fail(QStringLiteral("Invalid document entry"));
            return;
        }
        const auto entry = value.toObject();
        const QString id = entry.value(QStringLiteral("id")).toString();
        if (!entry.value(QStringLiteral("state")).isObject() ||
            id.isEmpty() || ids.contains(id) ||
            !d_->types.contains(entry.value(QStringLiteral("type")).toString())) {
            fail(QStringLiteral("Invalid document identity or type"));
            return;
        }
        ids.insert(id);
    }
    for (const auto &value : savedPins) {
        if (!value.isString() || !ids.contains(value.toString())) {
            fail(QStringLiteral("Invalid pinned document"));
            return;
        }
    }
    // ADS accepts both its compressed output and the original XML. Check the
    // complete stream before asking either live manager to change its layout.
    const auto decodeState = [&](const QString &key, bool innerLayer) -> QByteArray {
        const auto encoded = root.value(key).toString().toLatin1();
        const auto raw = QByteArray::fromBase64(encoded, QByteArray::AbortOnBase64DecodingErrors);
        if (raw.isEmpty()) return {};
        QByteArray xml;
        if (raw.startsWith("<?xml")) {
            if (raw.size() > 16 * 1024 * 1024) return {};
            xml = raw;
        } else {
            // Bound Qt qCompress 4-byte big-endian declared uncompressed size (max 16 MiB)
            if (raw.size() < 4) return {};
            const quint32 declared = qFromBigEndian<quint32>(
                reinterpret_cast<const uchar *>(raw.constData()));
            if (declared == 0 || declared > 16U * 1024U * 1024U) return {};
            xml = qUncompress(raw);
        }
        if (xml.isEmpty()) return {};
        QXmlStreamReader reader(xml);
        if (!reader.readNextStartElement() || reader.name() != u"QtAdvancedDockingSystem")
            return {};
        const int expected = reader.attributes().value(u"Containers").toInt();
        if (!innerLayer && reader.attributes().value(u"CentralWidget") != d_->hostDock->objectName())
            return {};
        QSet<QString> widgets;
        int containers = 0;
        while (!reader.atEnd()) {
            if (reader.readNext() != QXmlStreamReader::StartElement) continue;
            if (reader.name() == u"Container") ++containers;
            if (reader.name() == u"Widget") {
                const auto id = reader.attributes().value(u"Name").toString();
                if (widgets.contains(id)) return {};
                widgets.insert(id);
            }
        }
        if (reader.hasError() || containers < 1 || containers != expected ||
            (innerLayer && widgets != ids)) return {};
        return xml;
    };
    const auto outer = decodeState(QStringLiteral("outer"), false);
    const auto inner = decodeState(QStringLiteral("inner"), true);
    if (outer.isEmpty() || inner.isEmpty()) {
        fail(tr("Invalid dock layout data"));
        return;
    }

    const QString activeId = root.value(QStringLiteral("activeDocument")).toString();
    const QStringList existingIds = documentIds();

    // Run async close pre-check on all currently open documents BEFORE modifying or destroying any!
    QPointer<WorkbenchShell> self(this);
    requestClosePrecheck(existingIds, DocumentCloseReason::ReplaceLayout,
                         [this, self, existingIds, entries, savedPins, outer, inner, activeId,
                          done = std::move(done)](bool proceed) {
        if (!self) return;
        if (!proceed) {
            if (done) done(false, QString());
            return;
        }
        // Guard against newly opened documents arriving during async precheck without approval
        const QSet<QString> approvedSet(existingIds.cbegin(), existingIds.cend());
        for (const auto &curId : documentIds()) {
            if (!approvedSet.contains(curId)) {
                if (done) done(false, tr("Workspace documents changed before restoring layout; operation canceled"));
                return;
            }
        }
        QWidget staging;
        QList<QWidget *> prepared;
        for (const auto &value : entries) {
            const auto entry = value.toObject();
            auto *widget = d_->types.value(entry.value("type").toString()).create(
                entry.value("state").toObject(), &staging);
            if (!widget) {
                if (done) done(false, tr("Unable to restore document %1").arg(entry.value("id").toString()));
                return;
            }
            widget->setParent(&staging);
            prepared.append(widget);
        }

        // Keep the actual old docks alive until both managers accept the new state.
        // Observers should see only the committed document set.
        const bool prevUpdates = d_->window->updatesEnabled();
        d_->window->setUpdatesEnabled(false);
        auto restoreUpdates = qScopeGuard([this, prevUpdates]() {
            if (d_->window) d_->window->setUpdatesEnabled(prevUpdates);
        });
        QSignalBlocker events(this);
        const bool wasFocused = isDocumentFocused();
        const auto oldActive = activeDocumentId();
        if (wasFocused) toggleDocumentFocus();
        const auto oldInner = d_->inner->saveState();
        const auto oldOuter = d_->outer->saveState();
        const auto oldDocs = std::exchange(d_->documents, {});
        const auto oldPinOrder = std::exchange(d_->pinnedOrder, {});
        const auto oldPins = std::exchange(d_->pinnedIds, {});
        for (const auto &doc : oldDocs) {
            if (!doc.dock) continue;
            d_->inner->removeDockWidget(doc.dock);
            doc.dock->setParent(&staging);
        }
        d_->activeDocument.clear();
        for (qsizetype i = 0; i < entries.size(); ++i) {
            const auto entry = entries.at(i).toObject();
            const QString title = prepared.at(i)->windowTitle().isEmpty()
                ? entry.value("title").toString()
                : prepared.at(i)->windowTitle();
            attachDocument(entry.value("type").toString(), entry.value("id").toString(),
                           title, prepared.at(i));
        }
        const bool restored = d_->outer->restoreState(outer) && d_->inner->restoreState(inner);
        if (!restored) {
            const auto failedDocs = std::exchange(d_->documents, {});
            for (const auto &doc : failedDocs) {
                if (!doc.dock) continue;
                QObject::disconnect(doc.dock, nullptr, this, nullptr);
                d_->inner->removeDockWidget(doc.dock);
                delete doc.dock;
            }
            d_->documents = oldDocs;
            d_->pinnedOrder = oldPinOrder;
            d_->pinnedIds = oldPins;
            for (const auto &doc : oldDocs)
                if (doc.dock) d_->inner->addDockWidget(ads::CenterDockWidgetArea, doc.dock);
            d_->outer->restoreState(oldOuter);
            d_->inner->restoreState(oldInner);
        } else {
            for (const auto &doc : oldDocs) {
                if (doc.dock) QObject::disconnect(doc.dock, nullptr, this, nullptr);
            }
            d_->positionedFloatingPanels.clear();
        }
        sanitizeDocumentHostArea(d_->outer, d_->hostDock);
        if (d_->focus) d_->focus->setIgnoredArea(d_->hostDock->dockAreaWidget());
        if (!restored) {
            activateDocument(oldActive);
            if (wasFocused) toggleDocumentFocus();
            events.unblock();
            if (done) done(false, tr("Unable to apply dock layout"));
            return;
        }
        for (const auto &value : savedPins) {
            const auto id = value.toString();
            if (d_->pinnedIds.contains(id)) continue;
            d_->pinnedIds.insert(id);
            d_->pinnedOrder.append(id);
            if (auto it = d_->documents.find(id);
                it != d_->documents.end() && it->dock)
                decorateDocumentTab(it->dock);
        }
        schedulePinnedReorder();
        if (!activeId.isEmpty() && d_->documents.contains(activeId))
            activateDocument(activeId);
        events.unblock();
        for (const auto &id : oldDocs.keys()) emit documentClosed(id);
        for (const auto &id : documentIds()) emit documentOpened(id);
        emit activeDocumentChanged(activeDocumentId());
        if (done) done(true, QString());
    });
}

} // namespace workbench
