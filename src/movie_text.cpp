/**
 * SWF text handling: static glyph resolution, text render commands and the editable-text
 * editor surface split out of the tag/definition decoder. Members only, so movie.h remains
 * the sole contract and the decoder keeps owning tag parsing.
 */

#include "movie.h"
#include "filter.h"
#include "logger.h"
#include <QBuffer>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QImageReader>
#include <QFont>
#include <QPainterPathStroker>
#include <QLinearGradient>
#include <QRadialGradient>
#include <algorithm>
#include <bit>
#include <cmath>
#include <deque>
#include <functional>
#include <limits>
namespace nsr {
void Movie::resolveStaticTextGlyphs() {
    // DefineText may precede its font metadata. Resolve each retained run
    // after the full tag stream so font changes and advances remain intact.
    for (auto it = staticTexts.begin(); it != staticTexts.end(); ++it) {
        QString content;
        for (auto &run : it->runs) {
            const auto codes = fontGlyphCodes.value(run.fontId);
            run.text.clear();
            run.text.reserve(run.glyphs.size());
            for (const auto &glyph : run.glyphs)
                run.text.append(glyph.index < codes.size()
                                    ? QChar(codes[int(glyph.index)])
                                    : QChar(0x25a1));
            content += run.text;
        }
        if (!content.isEmpty())
            textContent.insert(it.key(), content);
    }
    // Keep compatibility metadata for recovered text records that could not
    // be parsed into the structured representation.
    for (auto it = textGlyphs.cbegin(); it != textGlyphs.cend(); ++it) {
        if (staticTexts.contains(it.key()))
            continue;
        const auto fontId = textFontIds.value(it.key(), 0);
        const auto codes = fontGlyphCodes.value(fontId);
        if (codes.isEmpty())
            continue;
        QString content;
        content.reserve(it.value().size());
        for (const auto glyph : it.value())
            content.append(glyph < codes.size() ? QChar(codes[int(glyph)]) : QChar(0x25A1));
        if (!content.isEmpty())
            textContent.insert(it.key(), content);
    }
}

QVector<TextRenderCommand> Movie::buildTextCommands(uint16_t textId) const {
    QVector<TextRenderCommand> commands;
    const auto definition = staticTexts.constFind(textId);
    if (definition == staticTexts.cend())
        return commands;
    commands.reserve(definition->runs.size());
    for (const auto &run : definition->runs) {
        if (run.glyphs.isEmpty())
            continue;
        const auto paths = fontGlyphPaths.value(run.fontId);
        const auto codes = fontGlyphCodes.value(run.fontId);
        const auto hasOutline = [&paths, &codes](const TextGlyph &glyph) {
            if (glyph.index >= paths.size() || glyph.index >= codes.size())
                return false;
            if (!paths[int(glyph.index)].isEmpty())
                return true;
            // A space has no contour by design. Its authored advance still
            // positions the following glyph, so it must not force the whole
            // DefineText run onto a host-font substitute.
            return QChar(codes[int(glyph.index)]).isSpace();
        };
        const bool complete = std::all_of(
            run.glyphs.cbegin(), run.glyphs.cend(), hasOutline);
        // The embedded glyph shapes are the authored text. Use them whenever every
        // code point in the run has an outline; only a genuinely incomplete font falls
        // back to a host family. Ruffle resolves DefineText through Glyph::from_swf and
        // renders that shape directly, so a host "A" is not a substitute for a custom
        // outline that happens to use code point 65.
        const bool useEmbeddedOutlines = complete;
        QPainterPath path;
        if (useEmbeddedOutlines) {
            qreal penX = run.offset.x();
            for (const auto &glyph : run.glyphs) {
                if (paths[int(glyph.index)].isEmpty()) {
                    penX += double(glyph.advance) / 20.;
                    continue;
                }
                QTransform glyphTransform;
                glyphTransform.translate(penX, run.offset.y());
                // Glyph coordinates use a font-version-specific em square.
                // parseGlyphPath already converts the outline from twips to
                // pixels, so apply the authored TextHeight relative to that
                // em square before the display transform.
                const auto emScale = fontGlyphEmScales.value(run.fontId, 1024.);
                const auto glyphScale = double(run.fontHeight) / emScale;
                glyphTransform.scale(glyphScale, glyphScale);
                auto glyphPath = glyphTransform.map(paths[int(glyph.index)]);
                glyphPath.setFillRule(paths[int(glyph.index)].fillRule());
                path.addPath(glyphPath);
                penX += double(glyph.advance) / 20.;
            }
            path.setFillRule(Qt::WindingFill);
        } else if (!run.text.isEmpty()) {
            const auto family = fontNames.value(run.fontId, QStringLiteral("Sans Serif"));
            QFont font(family);
            font.setStyleHint(QFont::SansSerif);
            font.setBold(fontBold.value(run.fontId, false));
            font.setItalic(fontItalic.value(run.fontId, false));
            font.setPixelSize(std::clamp(int(std::lround(double(run.fontHeight) / 20.)), 6, 96));
            const auto codes = fontGlyphCodes.value(run.fontId);
            const bool haveCodes = std::all_of(
                run.glyphs.cbegin(), run.glyphs.cend(), [&codes](const TextGlyph &glyph) {
                    return glyph.index < codes.size();
                });
            if (haveCodes) {
                // DefineText carries an advance for each glyph. Host font
                // metrics can differ from the embedded font, so place fallback
                // outlines at the SWF advances instead of letting QFont reflow
                // the run and crowd neighboring glyphs.
                auto penX = run.offset.x();
                for (const auto &glyph : run.glyphs) {
                    const auto character = QString(QChar(codes[int(glyph.index)]));
                    QPainterPath glyphPath;
                    glyphPath.addText(QPointF(0, 0), font, character);
                    const auto naturalAdvance = QFontMetricsF(font).horizontalAdvance(character);
                    const auto authoredAdvance = double(glyph.advance) / 20.;
                    QTransform glyphTransform;
                    glyphTransform.translate(penX, run.offset.y());
                    if (authoredAdvance > 0. && naturalAdvance > authoredAdvance)
                        glyphTransform.scale(authoredAdvance / naturalAdvance, 1.);
                    path.addPath(glyphTransform.map(glyphPath));
                    penX += authoredAdvance;
                }
            } else {
                path.addText(run.offset, font, run.text);
            }
        }
        if (path.isEmpty())
            continue;
        if (NSR_TRACE_ENABLED("NSR_TRACE_TEXT")) {
            std::string glyphDetails;
            for (const auto &glyph : run.glyphs) {
                const auto bounds = glyph.index < paths.size()
                                        ? paths[int(glyph.index)].boundingRect()
                                        : QRectF{};
                if (!glyphDetails.empty())
                    glyphDetails += ";";
                glyphDetails += std::to_string(glyph.index) + ":" +
                                std::to_string(glyph.advance) + "@" +
                                std::to_string(bounds.x()) + "," +
                                std::to_string(bounds.y()) + "," +
                                std::to_string(bounds.width()) + "," +
                                std::to_string(bounds.height());
            }
            Logger::global().scoped("movie.text").debug(
                "command id=" + std::to_string(textId) + " font=" +
                std::to_string(run.fontId) + " sizeTwips=" +
                std::to_string(run.fontHeight) + " offset=" +
                std::to_string(run.offset.x()) + "," + std::to_string(run.offset.y()) +
                " family=" + fontNames.value(run.fontId, QStringLiteral("Sans Serif")).toStdString() +
                " outlinesComplete=" + (complete ? "yes" : "no") +
                " outlineMode=" + (useEmbeddedOutlines
                                       ? "embedded"
                                       : "host-fallback:missing-glyph-outline") +
                " color=" + run.color.name(QColor::HexArgb).toStdString() +
                " matrix=" + std::to_string(definition->matrix.m11()) + "," +
                std::to_string(definition->matrix.m12()) + "," +
                std::to_string(definition->matrix.m21()) + "," +
                std::to_string(definition->matrix.m22()) + "," +
                std::to_string(definition->matrix.dx()) + "," +
                std::to_string(definition->matrix.dy()) + " glyphs=" +
                std::to_string(run.glyphs.size()) + " text=" + run.text.toStdString() +
                " glyphData=" + glyphDetails +
                " pathBounds=" + std::to_string(path.boundingRect().x()) + "," +
                std::to_string(path.boundingRect().y()) + "," +
                std::to_string(path.boundingRect().width()) + "," +
                std::to_string(path.boundingRect().height()));
        }
        auto transformedPath = definition->matrix.map(path);
        transformedPath.setFillRule(path.fillRule());
        commands.push_back({std::move(transformedPath), run.color});
    }
    return commands;
}

unsigned Movie::missingTextGlyphCount(uint16_t textId) const {
    const auto glyphs = textGlyphs.value(textId);
    const auto paths = fontGlyphPaths.value(textFontIds.value(textId));
    unsigned missing = glyphs.isEmpty() ? 1u : 0u;
    for (const auto glyph : glyphs)
        if (glyph >= paths.size() || paths.value(int(glyph)).isEmpty())
            ++missing;
    return missing;
}

bool Movie::applyEditableKey(int key, int modifiers) {
    Q_UNUSED(modifiers);
    if (editableTextAssets.isEmpty())
        return false;
    const auto id = editableTextTarget && editableTextAssets.contains(editableTextTarget)
                        ? editableTextTarget
                        : *editableTextAssets.cbegin();
    if (editableTextReadOnly.value(id, false))
        return false;
    auto editor = editableTextEditors.find(id);
    if (editor == editableTextEditors.end())
        return false;
    if (!editor->handleKey(key, modifiers))
        return false;
    textContent.insert(id, editor->value());
    invalidatePlacementCache();
    return true;
}

bool Movie::applyEditableText(const QString &value) {
    if (editableTextAssets.isEmpty())
        return false;
    const auto id = editableTextTarget && editableTextAssets.contains(editableTextTarget)
                        ? editableTextTarget
                        : *editableTextAssets.cbegin();
    if (editableTextReadOnly.value(id, false))
        return false;
    auto editor = editableTextEditors.find(id);
    if (editor == editableTextEditors.end() || !editor->insertText(value))
        return false;
    textContent.insert(id, editor->value());
    invalidatePlacementCache();
    return true;
}

QString Movie::takeEditableSubmission() {
    if (editableTextAssets.isEmpty())
        return {};
    const auto id = editableTextTarget && editableTextAssets.contains(editableTextTarget)
                        ? editableTextTarget
                        : *editableTextAssets.cbegin();
    const auto editor = editableTextEditors.find(id);
    if (editor == editableTextEditors.end())
        return {};
    return editor->takeSubmission();
}

QJsonObject Movie::editableTextState() const {
    QJsonObject state;
    for (auto it = editableTextEditors.cbegin(); it != editableTextEditors.cend(); ++it)
        state.insert(QString::number(it.key()), it.value().state());
    return state;
}

void Movie::restoreEditableTextState(const QJsonObject &state) {
    for (auto it = state.begin(); it != state.end(); ++it) {
        bool ok = false;
        const auto id = it.key().toUShort(&ok);
        if (!ok || !editableTextEditors.contains(id))
            continue;
        if (it.value().isString())
            editableTextEditors[id].setValue(it.value().toString());
        else if (it.value().isObject())
            editableTextEditors[id].restoreState(it.value().toObject());
        else
            continue;
        textContent.insert(id, editableTextEditors[id].value());
    }
}

uint16_t Movie::editableTextAtPoint(
    uint64_t tick, QPointF point, QSize size,
    const QHash<QString, TimelineRenderOverride> *frameOverrides,
    const QVector<RuntimeRenderItem> &runtimeItems,
    QString *parentInstanceKey) const {
    if (parentInstanceKey)
        parentInstanceKey->clear();
    if (timeline.frames.empty())
        return 0;
    const auto local = viewportPointToStage(point, size);
    if (!local)
        return 0;
    std::function<uint16_t(const Timeline &, uint64_t, QPointF, unsigned, const QString &)> hit;
    hit = [&](const Timeline &current, uint64_t frameTick, QPointF query,
              unsigned depth, const QString &instancePath) -> uint16_t {
        if (depth > 32 || current.frames.empty())
            return 0;
        auto frameIndex = size_t(frameTick % current.frames.size());
        if (depth == 0 && current.frames[frameIndex].isEmpty()) {
            const auto populated = std::find_if(
                current.frames.cbegin(), current.frames.cend(),
                [](const auto &placements) { return !placements.isEmpty(); });
            if (populated != current.frames.cend())
                frameIndex = size_t(std::distance(current.frames.cbegin(), populated));
        }
        const auto &frame = current.frames[frameIndex];
        auto it = frame.cend();
        while (it != frame.cbegin()) {
            --it;
            const auto &placement = it.value();
            if (!placement.visible || !placement.id)
                continue;
            const auto instanceKey = timelineInstanceKey(instancePath, it.key(), placement);
            const auto overrideIt = frameOverrides
                                        ? frameOverrides->constFind(instanceKey)
                                        : QHash<QString, TimelineRenderOverride>::const_iterator{};
            const bool hasOverride = frameOverrides && overrideIt != frameOverrides->cend();
            if (hasOverride && overrideIt->visible && !*overrideIt->visible)
                continue;
            const auto matrix = hasOverride && overrideIt->matrix
                                    ? *overrideIt->matrix : placement.matrix;
            bool invertible = false;
            const auto childPoint = matrix.inverted(&invertible).map(query);
            if (!invertible)
                continue;
            if (editableTextAssets.contains(placement.id) &&
                editableTextBounds.contains(placement.id) &&
                editableTextBounds.value(placement.id).contains(childPoint)) {
                if (parentInstanceKey)
                    *parentInstanceKey = instancePath;
                return placement.id;
            }
            const auto sprite = sprites.constFind(placement.id);
            if (sprite == sprites.cend())
                continue;
            const auto childTick = hasOverride && overrideIt->frame
                                       ? *overrideIt->frame
                                       : frameTick >= placement.birth
                                             ? frameTick - placement.birth : 0;
            if (const auto nested = hit(*sprite, childTick, childPoint, depth + 1,
                                        instanceKey))
                return nested;
        }
        return 0;
    };
    for (auto it = runtimeItems.crbegin(); it != runtimeItems.crend(); ++it) {
        const auto sprite = sprites.constFind(it->characterId);
        if (sprite == sprites.cend())
            continue;
        bool invertible = false;
        const auto query = it->matrix.inverted(&invertible).map(*local);
        if (invertible) {
            if (const auto nested = hit(*sprite, it->frame, query, 1, it->renderPath))
                return nested;
        }
    }
    return hit(timeline, tick, *local, 0, QStringLiteral("root"));
}

bool Movie::focusEditableText(uint64_t tick, bool backwards) const {
    if (editableTextAssets.isEmpty())
        return false;
    QVector<uint16_t> order;
    if (!timeline.frames.empty()) {
        const auto &frame = timeline.frames[size_t(tick % timeline.frames.size())];
        for (auto it = frame.cbegin(); it != frame.cend(); ++it)
            if (editableTextAssets.contains(it->id) && !order.contains(it->id))
                order.push_back(it->id);
    }
    for (const auto id : editableTextAssets)
        if (!order.contains(id))
            order.push_back(id);
    if (order.isEmpty())
        return false;
    auto index = order.indexOf(editableTextTarget);
    if (index < 0)
        index = backwards ? 0 : -1;
    index = backwards ? (index - 1 + order.size()) % order.size()
                      : (index + 1) % order.size();
    editableTextTarget = order.at(index);
    return true;
}

QString Movie::editableTextDisplayValue(uint16_t id) const {
    const auto value = textContent.value(id);
    if (!editableTextPassword.value(id, false))
        return value;
    QString masked;
    masked.reserve(value.size());
    for (const auto ch : value)
        masked.append(ch == '\n' || ch == '\r' ? ch : QChar(0x2022));
    return masked;
}

} // namespace nsr
