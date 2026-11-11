#pragma once
#include "abc.h"
#include "text_editor.h"
#include <QBrush>
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QMap>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QSet>
#include <QVector3D>
#include <flashlite/swf.h>
#include <optional>
namespace nsr {
struct Fill {
    QBrush brush;
    uint16_t bitmap = 0;
    QTransform transform;
};
struct Layer {
    QPainterPath path;
    Fill fill;
    Fill strokeFill;
    QPen pen = Qt::NoPen;
    bool stroke = false;
};
struct Shape {
    QRectF bounds;
    std::vector<Layer> layers;
};
struct Placement {
    uint16_t id = 0;
    QTransform matrix;
    double alpha = 1;
    uint8_t blendMode = 0;
    QString className;
    // PlaceObject instance name (distinct from the optional PlaceObject3
    // class name). Scripts use this name to resolve timeline children.
    QString instanceName;
    bool image = false;
    bool cacheAsBitmap = false;
    bool surface = false;
    bool visible = true;
    uint8_t filterCount = 0;
    QByteArray filterData;
    uint16_t clipDepth = 0;
    double morphRatio = 0;
    QVector3D colorMul{1, 1, 1};
    QVector3D colorAdd{0, 0, 0};
    uint64_t birth = 0;
};
inline QString timelineInstanceKey(const QString &parentPath, uint16_t depth,
                                   const Placement &placement) {
    return parentPath + "/" + QString::number(depth) + ":" +
           QString::number(placement.id) + ":" +
           QString::number(placement.instanceName.size()) + ":" + placement.instanceName;
}
struct TimelineRenderOverride {
    std::optional<uint64_t> frame;
    std::optional<QTransform> matrix;
    std::optional<double> alpha;
    std::optional<bool> visible;
};
struct RuntimeRenderItem {
    uint16_t characterId = 0;
    uint64_t frame = 0;
    QTransform matrix;
    double alpha = 1.;
};
struct ButtonRecord {
    uint8_t stateFlags = 0;
    uint16_t characterId = 0;
    uint16_t depth = 0;
    QTransform matrix;
    uint8_t blendMode = 0;
};
using Frame = QMap<uint16_t, Placement>;
struct Timeline {
    std::vector<Frame> frames;
    QMap<uint64_t, QString> labels;
    QMap<uint64_t, QColor> backgroundFrames;
    QSet<uint64_t> anchors;
    QMap<uint64_t, QByteArray> frameScripts;
    std::optional<uint64_t> frameForLabel(const QString &label) const;
};
struct Sound {
    QByteArray data;
    QString format;
    uint32_t samples = 0;
    double rate = 0;
    uint8_t channels = 1;
    uint8_t bits = 8;
};
struct VideoStream {
    uint16_t id = 0;
    uint16_t frames = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t deblocking = 0;
    bool smoothing = false;
    uint8_t codec = 0;
};
struct MorphBitmapStyle {
    uint16_t bitmap = 0;
    QTransform start;
    QTransform end;
};
struct MorphLineStyle {
    double startWidth = 1;
    double endWidth = 1;
    QColor startColor;
    QColor endColor;
};
struct ActionRecord {
    uint8_t opcode = 0;
    QByteArray payload;
    uint32_t offset = 0;
};
struct ClipActionSet {
    uint32_t eventFlags = 0;
    int keyCode = -1;
    // Button2 producers occasionally use aliases or retain transition bits
    // that are not represented by the session's semantic masks. Preserve the
    // original condition so dispatch can make a lossless decision.
    uint16_t conditionFlags = 0;
    QVector<ActionRecord> records;
};
struct Asset {
    uint16_t id;
    QString kind;
    QString detail;
};
struct Movie {
    static constexpr qsizetype kDegradedRecoveryBytes = 256 * 1024;
    static QVector<ActionRecord> decodeActionRecords(const QByteArray &bytes);
    void resolveStaticTextGlyphs();
    unsigned missingTextGlyphCount(uint16_t textId) const;
    bool applyEditableKey(int key, int modifiers = 0);
    bool applyEditableText(const QString &value);
    QString takeEditableSubmission();
    QJsonObject editableTextState() const;
    void restoreEditableTextState(const QJsonObject &state);
    uint16_t editableTextAtPoint(uint64_t tick, QPointF point, QSize size) const;
    bool focusEditableText(uint64_t tick, bool backwards = false) const;
    QString editableTextDisplayValue(uint16_t id) const;
    void setEditableTextTarget(uint16_t id) const { editableTextTarget = id; }
    uint16_t editableTextTargetId() const { return editableTextTarget; }
    QString path;
    QByteArray hash;
    flashlite::Swf swf;
    QMap<uint16_t, Shape> shapes;
    QMap<uint16_t, QImage> images;
    QMap<uint16_t, QByteArray> binaryData;
    // Unknown producer metadata is retained when it is bounded and otherwise
    // harmless, allowing future tags to survive a load without being treated
    // as executable display content.
    QMap<uint16_t, QVector<QByteArray>> opaqueTags;
    QByteArray jpegTables;
    QMap<uint16_t, QRectF> scalingGrids;
    QMap<uint16_t, Timeline> sprites;
    QMap<uint16_t, Sound> sounds;
    QMap<uint16_t, VideoStream> videoStreams;
    QMap<uint16_t, QVector<QByteArray>> videoFrames;
    // Stream headers and their blocks are retained as a separate ordered
    // payload. Decoding/scheduling remains an audio-backend concern.
    QVector<Sound> streamSounds;
    QMap<uint16_t, QString> textAssets;
    QMap<uint16_t, QString> textContent;
    QSet<uint16_t> editableTextAssets;
    QMap<uint16_t, QRectF> editableTextBounds;
    QMap<uint16_t, bool> editableTextMultiline;
    QMap<uint16_t, bool> editableTextReadOnly;
    QMap<uint16_t, bool> editableTextPassword;
    QMap<uint16_t, int> editableTextMaxLength;
    QMap<uint16_t, TextEditor> editableTextEditors;
    mutable uint16_t editableTextTarget = 0;
    QMap<uint16_t, QString> fontNames;
    QMap<uint16_t, QByteArray> fontAlignZones;
    QMap<uint16_t, QByteArray> font4Data;
    QMap<uint16_t, QByteArray> textSettings;
    QString metadata;
    // Producer/debug metadata is retained so these optional tags do not
    // become false-positive unsupported-tag diagnostics.
    QByteArray productInfo;
    QByteArray debugId;
    QMap<uint16_t, QVector<uint16_t>> fontGlyphCodes;
    QMap<uint16_t, QVector<QPainterPath>> fontGlyphPaths;
    QMap<uint16_t, QVector<uint16_t>> textGlyphs;
    QMap<uint16_t, QVector<int>> textAdvances;
    QMap<uint16_t, QColor> textColors;
    QMap<uint16_t, double> textFontHeights;
    QMap<uint16_t, QPointF> textOffsets;
    QMap<uint16_t, uint16_t> textFontIds;
    QSet<uint16_t> buttonAssets;
    QMap<uint16_t, QVector<ButtonRecord>> buttonRecords;
    QMap<uint16_t, QByteArray> buttonActions;
    QMap<uint16_t, QByteArray> clipActions;
    QMap<uint16_t, QVector<ActionRecord>> buttonActionRecords;
    QMap<uint16_t, QVector<ClipActionSet>> buttonActionSets;
    // DefineButtonSound maps the four button state transitions to sound
    // character IDs. SoundInfo timing/envelope fields are retained by the
    // timeline/audio layer when it is available.
    QMap<uint16_t, QVector<uint16_t>> buttonSounds;
    QMap<uint16_t, QVector<ActionRecord>> clipActionRecords;
    QMap<uint16_t, QVector<ClipActionSet>> clipActionSets;
    QMap<uint16_t, double> morphRatios;
    QMap<uint16_t, QPair<QRectF, QRectF>> morphBounds;
    QMap<uint16_t, QPair<QVector<QPointF>, QVector<QPointF>>> morphEdges;
    QMap<uint16_t, QPair<QVector<uint32_t>, QVector<uint32_t>>> morphEdgeStyles;
    QMap<uint16_t, QPair<QVector<QColor>, QVector<QColor>>> morphFillPalettes;
    QMap<uint16_t, QPair<QColor, QColor>> morphFillColors;
    QMap<uint16_t, MorphBitmapStyle> morphBitmapStyles;
    QMap<uint16_t, QMap<uint32_t, MorphBitmapStyle>> morphBitmapPalettes;
    QMap<uint16_t, MorphLineStyle> morphLineStyles;
    QSet<uint16_t> placeholders;
    Timeline timeline;
    QMap<uint64_t, QString> frameLabels;
    QSet<uint64_t> frameAnchors;
    QMap<uint64_t, QByteArray> frameScripts;
    // DoInitAction records are keyed by their target sprite. They execute
    // once when the movie is opened, before frame input is delivered.
    QMap<uint16_t, QByteArray> initActions;
    std::vector<Abc> abc;
    std::vector<Asset> assets;
    QStringList warnings;
    QString documentClass;
    QMap<uint16_t, QString> symbolClasses;
    // ExportAssets names are part of the SWF linkage surface. Keep them even
    // when no ActionScript class consumes the export so loaders can resolve
    // local resources without treating the tag as unsupported.
    QMap<uint16_t, QString> exports;
    QMap<QString, QMap<uint16_t, QString>> imports;
    // StartSound records are timeline metadata; the runtime can consume these
    // at frame dispatch time while the parser remains independent of audio
    // backends.
    QMap<uint64_t, QVector<uint16_t>> frameSounds;
    QColor background = Qt::white;
    QMap<uint64_t, QColor> backgroundFrames;
    bool scripts = false, complete = true;
    size_t decodedBytes = 0, placements = 0, geometryRecords = 0;
    static std::unique_ptr<Movie> load(const QString &path);
    static std::unique_ptr<Movie> loadBytes(const QByteArray &bytes, QString virtualPath = {});
    QImage render(uint64_t tick, QSize size, int asset = -1,
                  const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                  const QVector<RuntimeRenderItem> &runtimeItems = {}) const;
    // Resolve a decoded button state without coupling display/input code to
    // SWF record layout. State masks use up=1, over=2, down=4.
    uint16_t buttonStateCharacter(uint16_t buttonId, uint8_t stateMask) const;
    uint16_t buttonHitCharacter(uint16_t buttonId) const;
    void setButtonVisualState(uint16_t buttonId, uint8_t stateMask) const;
    uint8_t buttonVisualState(uint16_t buttonId) const { return buttonVisualStates.value(buttonId, 1); }
    void setAllButtonVisualStates(uint8_t stateMask) const;
    uint16_t buttonAtPoint(uint64_t tick, QPointF point, QSize size) const;
    QRectF characterBounds(uint16_t id, uint64_t tick = 0) const;
    QVector<QByteArray> frameScriptsAt(uint64_t frame) const;
    std::optional<uint64_t> frameForLabel(const QString &label) const;
    void drawCharacter(QPainter &p, uint16_t id, uint64_t tick, unsigned recursion = 0,
                       QVector3D colorMul = {1, 1, 1}, QVector3D colorAdd = {0, 0, 0},
                       const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                       const QString &instancePath = {}) const;
    void drawTimeline(QPainter &p, const Timeline &t, uint64_t tick, unsigned recursion = 0,
                      QVector3D colorMul = {1, 1, 1}, QVector3D colorAdd = {0, 0, 0},
                      const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                      const QString &instancePath = {}) const;
    QString summary() const;
    // Runtime/front-end integrations call this after replacing a display
    // resource or mutating an asset generation that may be cached.
    void invalidatePlacementCache() const {
        placementBitmapCache.clear();
        placementCacheSourceHash.clear();
        placementCacheSize = {};
    }

  private:
    QSet<uint16_t> defined;
    mutable unsigned renderBudget = 0;
    mutable QHash<quint64, QImage> placementBitmapCache;
    mutable QHash<uint16_t, uint8_t> buttonVisualStates;
    mutable QByteArray placementCacheSourceHash;
    mutable QSize placementCacheSize;
    void claim(uint16_t id) {
        if (!id || defined.contains(id))
            fail("Duplicate or zero character ID");
        defined.insert(id);
    }
    void validateReferences();
    Timeline parseTags(Reader &r, unsigned recursion);
    void warning(const QString &s) {
        complete = false;
        if (!warnings.contains(s) && warnings.size() < 150)
            warnings << s;
    }
    Shape parseShape(Reader &r, int version);
    Fill parseFill(Reader &r, int version);
};
} // namespace nsr
