#pragma once
#include "abc.h"
#include "avm1_schema.h"
#include "text_editor.h"
#include "vm_instruction.h"
#include <QtGlobal>
#include <QBrush>
#include <QColor>
#include <QHash>
#include <QImage>
#include <QJsonObject>
#include <QMap>
#include <QMultiMap>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QSet>
#include <QStringList>
#include <QVector3D>
#include <flashlite/swf.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
namespace nsr {
/// SWF display-object matrix mirroring the reference's `render/src/matrix.rs`:
/// FLOAT (f32) coefficients -- the file's 16.16 fields widen to f32 and every
/// composition step is float multiply-add -- plus an INTEGER-Twips translation
/// that lands on the twip grid at EVERY level. Composition maps the child's
/// translation through the parent's coefficients and rounds it with the
/// reference's `round_to_i32` (round-half-to-even, NaN/infinite answers 0, an
/// out-of-range value clamps to the minimum) before adding the parent's own
/// integer translation, and a point map rounds the same way, so composed
/// translations and mapped corners agree with the reference to the twip
/// instead of accumulating a fixed-point truncation (SnakeMania's `body` at
/// -12793 twips under a 1.0000305 x-scale answers -12593, not the -12594 an
/// arithmetic shift floors to).
struct DisplayMatrix {
    float a = 1.f;
    float b = 0.f;
    float c = 0.f;
    float d = 1.f;
    std::int32_t tx = 0; // twips
    std::int32_t ty = 0; // twips

    /// The reference's `swf::Matrix -> ruffle_render::matrix::Matrix`
    /// conversion (`render/src/matrix.rs:271`): the file's 16.16 term widened to
    /// an f32 coefficient.
    static float fromRawFixed16(std::int32_t raw) { return float(raw) / 65536.f; }
    /// The 16.16 raw term the file writes for a decomposed coefficient, i.e.
    /// the `__matrixA..__matrixD` cache's storage unit.
    static std::int32_t toRawFixed16(double value) {
        const auto scaled = std::isfinite(value) ? value * 65536. : 0.;
        if (scaled >= 2147483647.)
            return 2147483647;
        if (scaled <= -2147483648.)
            return INT32_MIN;
        return std::int32_t(std::trunc(scaled));
    }
    /// A coefficient that came from a decomposition rather than from the file,
    /// snapped to the 16.16 grid the file writes and then widened.
    static float fromFloat(double value) { return fromRawFixed16(toRawFixed16(value)); }
    /// The reference's `round_to_i32` (render/src/matrix.rs:301).
    static std::int32_t roundToInt(float value) {
        if (!std::isfinite(value))
            return 0;
        if (value >= 2147483648.f)
            return INT32_MIN;
        const auto rounded = std::nearbyint(value); // ties to even, like `round_ties_even`
        if (rounded <= -2147483648.)
            return INT32_MIN;
        return std::int32_t(rounded);
    }
    /// The reference's `Matrix * Matrix` (render/src/matrix.rs:185): float
    /// coefficients, and the translation is rounded to the twip grid before the
    /// parent's integer translation is added (`wrapping_add`).
    DisplayMatrix mul(const DisplayMatrix &rhs) const {
        const auto rhsX = float(rhs.tx);
        const auto rhsY = float(rhs.ty);
        return DisplayMatrix{
            a * rhs.a + c * rhs.b,
            b * rhs.a + d * rhs.b,
            a * rhs.c + c * rhs.d,
            b * rhs.c + d * rhs.d,
            std::int32_t(uint32_t(roundToInt(a * rhsX + c * rhsY)) + uint32_t(tx)),
            std::int32_t(uint32_t(roundToInt(b * rhsX + d * rhsY)) + uint32_t(ty))};
    }
    /// The reference's `Matrix * Point<Twips>` (render/src/matrix.rs:205).
    std::int32_t mapX(std::int32_t x, std::int32_t y) const {
        return std::int32_t(uint32_t(roundToInt(a * float(x) + c * float(y))) + uint32_t(tx));
    }
    std::int32_t mapY(std::int32_t x, std::int32_t y) const {
        return std::int32_t(uint32_t(roundToInt(b * float(x) + d * float(y))) + uint32_t(ty));
    }
};
struct GradientStop {
    uint8_t ratio = 0;
    QColor color;
};
struct Fill {
    QBrush brush;
    uint16_t bitmap = 0;
    QTransform transform;
    // The authored fill-style TABLE beside the tessellatable brush. The brush alone cannot
    // answer what a gradient fixture asserts: the style kind, the style matrix as the tag
    // authored it (scale coefficients plus the translate pair in display pixels), the spread
    // and interpolation modes and every stop's ratio and RGBA channels. The reference keeps
    // the `swf::Shape` styles verbatim on the graphic (`Graphic::from_swf_tag`), so the
    // debug surface reads the parse, not a re-encode of the brush.
    uint8_t style = 0; // 0 solid, 1 linear, 2 radial, 3 focal, 4 bitmap
    uint8_t spread = 0; // 0 pad, 1 reflect, 2 repeat
    uint8_t interpolation = 0; // 0 rgb, 1 linear rgb
    bool smoothed = false;
    bool repeating = false;
    QTransform styleMatrix; // scale coefficients as authored, translation in display pixels
    QVector<GradientStop> stops;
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
    Qt::FillRule fillRule = Qt::OddEvenFill;
    std::vector<Layer> layers;
    // The parsed fill styles in authored order, index 0 being fill style 1, the same
    // `ShapeStyles::fill_styles` list the reference worker answers as
    // `avm1.shape.<id>.fill<i>.*` scalars.
    QVector<Fill> fillStyles;
};
struct TextGlyph {
    uint16_t index = 0;
    int advance = 0; // authored twips
};
struct TextRun {
    uint16_t fontId = 0;
    uint16_t fontHeight = 0; // authored twips
    QColor color{230, 210, 255};
    QPointF offset; // display pixels, relative to the TextMatrix
    QVector<TextGlyph> glyphs;
    QString text;
};
struct StaticText {
    QRectF bounds;
    QTransform matrix;
    QVector<TextRun> runs;
};
struct TextRenderCommand {
    QPainterPath glyphs; // object-local coordinates, ready for the display transform
    QColor color;
};
struct SoundEnvelopePoint {
    uint32_t position44 = 0;
    uint16_t leftLevel = 0;
    uint16_t rightLevel = 0;
};
struct SoundInfo {
    bool syncStop = false;
    bool syncNoMultiple = false;
    std::optional<uint32_t> inPoint;
    std::optional<uint32_t> outPoint;
    std::optional<uint16_t> loopCount;
    QVector<SoundEnvelopePoint> envelope;
};
struct TimelineSoundCue {
    uint16_t soundId = 0;
    SoundInfo info;
};
struct EditableTextLayout {
    uint8_t alignment = 0;
    uint16_t leftMargin = 0; // authored twips
    uint16_t rightMargin = 0; // authored twips
    int16_t indent = 0; // authored twips; signed in producer output
    int16_t leading = 0; // authored twips
};
/** Precomputed front-end validation result for one decoded action record. */
enum class Avm1RecordValidation : uint8_t {
    Unchecked,
    Valid,
    UnknownAction,
    Unavailable,
    InvalidOperands,
};
/** Decoded AVM1 action record plus validated source and canonical VM metadata. */
struct ActionRecord {
    uint8_t opcode = 0;
    QByteArray payload;
    uint32_t offset = 0;
    // Preserve the authoring SWF's version for version-gated AVM1 operands,
    // including actions originating in loaded child movies.
    uint8_t swfVersion = 0;
    Avm1ActionDisposition disposition = Avm1ActionDisposition::Unknown;
    bool schemaDefined = false;
    bool available = false;
    bool schemaApplied = false;
    bool operandsValid = true;
    /** Canonical VM operation and source location used after dialect validation. */
    VmInstruction vmInstruction;
    Avm1RecordValidation validation = Avm1RecordValidation::Unchecked;
};
/** Immutable decoded AVM1 action block shared across repeated timeline entries. */
struct Avm1Program {
    uint8_t swfVersion = 0;
    /** Original block bytes used to verify compact cache-key matches. */
    QByteArray sourceBytes;
    QVector<ActionRecord> instructions;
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
struct MorphPath {
    uint32_t startFillStyle = 0;
    uint32_t endFillStyle = 0;
    uint32_t startLineStyle = 0;
    uint32_t endLineStyle = 0;
    bool startStrokeOnly = false;
    bool endStrokeOnly = false;
    QVector<QPointF> start;
    QVector<QPointF> end;
    /** Parallel to start/end: nonzero marks a quadratic control point, so
     * the renderer can tessellate the interpolated curve in device space
     * after the placement matrix, as the reference rasterizer does. */
    QVector<uint8_t> startCurve;
    QVector<uint8_t> endCurve;
    /** Nonzero entries start a new subpath after an EndEdges move-to that
     * does not line up with the corresponding StartEdges contour. */
    QVector<uint8_t> moveTo;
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
    bool visible = true;
    std::optional<QColor> opaqueBackground;
    uint8_t filterCount = 0;
    QByteArray filterData;
    uint16_t clipDepth = 0;
    // The ClipDepth FLAG, distinct from the value: a flagged placement defines a clip
    // region instead of joining the display list, so the runtime must not treat it as
    // a placed instance even when the clip depth itself is 0.
    bool clipDepthFlag = false;
    std::optional<double> morphRatio;
    QVector3D colorMul{1, 1, 1};
    QVector3D colorAdd{0, 0, 0};
    // CXFORMWITHALPHA's fourth additive channel is a raw signed alpha unit,
    // applied after the multiplier to each rendered source color.
    double alphaAdd = 0;
    uint64_t birth = 0;
    // Monotonic PlaceObject tag order within this timeline. The reference assigns an
    // unnamed display object's `instanceN` when the PLACEMENT TAG instantiates it, so
    // sibling names follow authored tag order even when the display list (and NSR's
    // depth-keyed Frame) is sorted by depth. `alcohol&ammo.swf` opens with depth 44
    // before depth 42; a depth-sorted name walk swapped `instance1`/`instance2`.
    uint64_t authoredOrder = 0;
    // Relative order of this placement tag within its authored frame.
    uint64_t frameTagOrder = 0;
    QVector<ClipActionSet> clipActions;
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
    std::optional<QString> text;
    QHash<uint16_t, QString> nestedEditText;
};
struct RuntimeRenderItem {
    uint16_t characterId = 0;
    uint64_t frame = 0;
    QTransform matrix;
    double alpha = 1.;
    QString instanceName;
    // The runtime instance's unique render-path prefix (`runtime:charId:depth`):
    // refresh inserts `renderPath/depth:id:nameLen:name` frame overrides under it
    // and `drawCharacter` passes it as the subtree's instance path, so the clone's
    // authored descendants take their playheads from refresh instead of the
    // frozen `age - birth` derivation (SnakeMania duplicates a stopped one-frame
    // body template whose placed segment keeps advancing on the session clock).
    QString renderPath;
    // The reference's cloneSprite copies the source's full color transform, so
    // a runtime duplicate paints with the template's tint (SnakeMania colors
    // every player's snake by tiling the black body symbol with a red/blue CT).
    QVector3D colorMul{1, 1, 1};
    QVector3D colorAdd{0, 0, 0};
    double alphaAdd = 0;
    // Dynamic clone's parent and display depth let input walks merge it with
    // authored placements instead of treating every clone as a stage overlay.
    QString parentPath;
    uint16_t timelineDepth = 0;
};
struct ButtonRecord {
    uint8_t stateFlags = 0;
    uint16_t characterId = 0;
    uint16_t depth = 0;
    QTransform matrix;
    uint8_t blendMode = 0;
    // DefineButton2 records carry a full color transform beside the matrix
    // (SWF tag 34 CTA field). SnakeMania paints its button chips by
    // multiplying a solid-black rectangle character (mul 0.6015 add 82)
    // and recolors it per state (blue OVER, red DOWN), so dropping the
    // pair renders every chip black and hides the state feedback.
    QVector3D colorMul{1, 1, 1};
    QVector3D colorAdd{0, 0, 0};
    double alpha = 1.;
    double alphaAdd = 0.;
};
using Frame = QMap<uint16_t, Placement>;
struct Timeline {
    std::vector<Frame> frames;
    // Ruffle distinguishes a stream that reached an explicit End tag from a
    // truncated sprite body; an unclosed clip stops on its final loaded frame.
    bool hasEndTag = false;
    // Cumulative tag counts at each ShowFrame boundary. The root uses these to
    // expose progressive framesLoaded state without treating opaque tag payload
    // bytes as equivalent to parsed timeline work.
    std::vector<uint64_t> frameTagEnds;
    // Depths an authored RemoveObject/RemoveObject2 erased from each frame's placement map, so the
    // refresh can tell an explicit removal from a placement that was merely never carried in.
    QMap<uint64_t, QSet<uint16_t>> removedDepths;
    QMap<uint64_t, QVector<TimelineSoundCue>> frameSounds;
    // A frame may have several FrameLabel aliases (e.g. bugz's `check` and
    // `loop` labels on frame 2). Keep each alias so ActionCall/GotoLabel can
    // resolve any authored name on that frame.
    QMultiMap<uint64_t, QString> labels;
    QMap<uint64_t, QColor> backgroundFrames;
    QSet<uint64_t> anchors;
    QMap<uint64_t, QVector<QByteArray>> frameScripts;
    QMap<uint64_t, QVector<uint64_t>> frameScriptTagOrders;
    QVector<uint16_t> streamSoundIndices;
    // Stream segment IDs whose SoundStreamBlock tags occur at each frame.
    QMap<uint64_t, QVector<uint16_t>> streamBlockSoundIndices;
    /** @return Zero-based frame index for a label, used by timeline indexing. */
    std::optional<uint64_t> frameIndexForLabel(const QString &label,
                                               bool caseInsensitive = false) const;
    /** @return One-based frame number for a label, matching AVM1 `_currentframe` and Ruffle. */
    std::optional<uint64_t> frameForLabel(const QString &label,
                                          bool caseInsensitive = false) const;
};

/**
 * Compare two authored frames for display-list rebinding equivalence.
 * @param left First frame.
 * @param right Second frame.
 * @return Whether both frames install the same active placements with the same authored state.
 * @remarks A goto between equivalent frames still changes the playhead and queues the destination
 *          frame's DoAction, but rebuilding the display list cannot change what is shown. Frames
 *          with clip actions are never treated as equivalent because event bindings may differ.
 */
inline bool timelineFramesBindEquivalent(const Frame &left, const Frame &right) {
    if (left.size() != right.size())
        return false;
    for (auto it = left.cbegin(); it != left.cend(); ++it) {
        const auto other = right.constFind(it.key());
        if (other == right.cend())
            return false;
        const auto &a = it.value();
        const auto &b = other.value();
        if (!a.clipActions.isEmpty() || !b.clipActions.isEmpty())
            return false;
        if (a.id != b.id || a.matrix != b.matrix || a.alpha != b.alpha ||
            a.alphaAdd != b.alphaAdd ||
            a.blendMode != b.blendMode || a.className != b.className ||
            a.instanceName != b.instanceName || a.image != b.image ||
            a.cacheAsBitmap != b.cacheAsBitmap || a.visible != b.visible ||
            a.opaqueBackground != b.opaqueBackground || a.filterCount != b.filterCount ||
            a.filterData != b.filterData || a.clipDepth != b.clipDepth ||
            a.clipDepthFlag != b.clipDepthFlag || a.morphRatio != b.morphRatio ||
            a.colorMul != b.colorMul || a.colorAdd != b.colorAdd || a.birth != b.birth ||
            a.authoredOrder != b.authoredOrder)
            return false;
    }
    return true;
}

/**
 * Compare two timeline positions for display-list rebinding equivalence.
 * @param timeline Timeline that owns both positions.
 * @param left Zero-based frame index of the source position.
 * @param right Zero-based frame index of the destination position.
 * @return Whether the frames install the same placements and share the same removal history.
 * @remarks Identical placement maps can still differ in which depths an authored RemoveObject
 *          erased, which affects later re-entry bookkeeping, so removal sets are part of the key.
 */
inline bool timelineFramesBindEquivalent(const Timeline &timeline, size_t left, size_t right) {
    if (left >= timeline.frames.size() || right >= timeline.frames.size() || left == right)
        return false;
    const auto leftRemovals = timeline.removedDepths.constFind(uint64_t(left));
    const auto rightRemovals = timeline.removedDepths.constFind(uint64_t(right));
    const auto leftSet = leftRemovals == timeline.removedDepths.cend() ? QSet<uint16_t>{}
                                                                      : leftRemovals.value();
    const auto rightSet = rightRemovals == timeline.removedDepths.cend()
                              ? QSet<uint16_t>{}
                              : rightRemovals.value();
    return leftSet == rightSet &&
           timelineFramesBindEquivalent(timeline.frames[left], timeline.frames[right]);
}

struct Scene {
    QString name;
    uint32_t offset = 0;
};
struct Sound {
    QByteArray data;
    QString format;
    uint32_t samples = 0;
    uint16_t streamSampleCount = 0;
    std::optional<uint64_t> firstStreamBlockFrame;
    double rate = 0;
    uint8_t channels = 1;
    uint8_t bits = 8;
    int16_t latencySeek = 0;
    struct StreamBlock {
        uint64_t frame = 0;
        uint16_t sampleCount = 0;
        int16_t seekSamples = 0;
        QByteArray data;
    };
    QVector<StreamBlock> streamBlocks;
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
struct MorphGradientStyle {
    uint8_t kind = 1; // 1 linear, 2 radial, 3 focal
    QTransform startMatrix;
    QTransform endMatrix;
    uint8_t spread = 0;
    uint8_t interpolation = 0;
    QVector<GradientStop> startStops;
    QVector<GradientStop> endStops;
    double startFocal = 0;
    double endFocal = 0;
};
struct MorphLineStyle {
    // Parsed from twips to stage pixels in movie_tags.cpp.
    double startWidth = 1;
    double endWidth = 1;
    QColor startColor;
    QColor endColor;
};
struct Asset {
    uint16_t id;
    QString kind;
    QString detail;
};
/** @brief The stage quality seen by all AVM1 timelines and loaded levels. */
struct StageQuality {
    enum Mode {
        Low,
        Medium,
        High,
        Best,
        High8x8,
        High8x8Linear,
        High16x16,
        High16x16Linear,
    };
    Mode mode = High;
    Mode returnMode = High;

    /** @brief Resolve a case-insensitive AVM quality name. */
    static std::optional<Mode> parse(const QString &value);
    /** @brief Return the AVM-facing uppercase quality name. */
    QString name() const;
    /** @brief Return the stable lowercase protocol token, including Linear variants. */
    QString token() const;
    /** @brief Return the desktop menu label for this exact quality mode. */
    QString displayName() const;
    int samples() const;
    bool linear() const {
        return mode == High8x8Linear || mode == High16x16Linear;
    }
    bool smoothBitmaps() const {
        return mode == Best || mode == High8x8 || mode == High8x8Linear ||
               mode == High16x16 || mode == High16x16Linear;
    }
    double highQuality() const { return mode == Best ? 2. : mode == High ? 1. : 0.; }
    void set(Mode next) {
        if (next != Low)
            returnMode = next;
        mode = next;
    }
    /** @brief ToggleQuality preserves the exact previously selected non-Low mode. */
    void toggle() {
        if (mode == Low)
            mode = returnMode == Low ? High : returnMode;
        else {
            returnMode = mode;
            mode = Low;
        }
    }
};

struct Movie {
    static constexpr qsizetype kDegradedRecoveryBytes = 256 * 1024;
    static QVector<ActionRecord> decodeActionRecords(const QByteArray &bytes,
                                                     uint8_t swfVersion = 0);
    /** Resolve one immutable AVM1 action block and reuse it across frame entries. */
    std::shared_ptr<const Avm1Program> avm1Program(const QByteArray &bytes,
                                                  uint8_t swfVersion = 0) const;
    void resolveStaticTextGlyphs();
    unsigned missingTextGlyphCount(uint16_t textId) const;
    QVector<TextRenderCommand> buildTextCommands(uint16_t textId) const;
    bool applyEditableKey(int key, int modifiers = 0);
    bool applyEditableText(const QString &value);
    QString takeEditableSubmission();
    QJsonObject editableTextState() const;
    void restoreEditableTextState(const QJsonObject &state);
    /** Map a physical viewport point into this movie's stage coordinates. */
    std::optional<QPointF> viewportPointToStage(QPointF point, QSize size) const;
    uint16_t editableTextAtPoint(
        uint64_t tick, QPointF point, QSize size,
        const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
        const QVector<RuntimeRenderItem> &runtimeItems = {},
        QString *parentInstanceKey = nullptr) const;
    bool focusEditableText(uint64_t tick, bool backwards = false) const;
    QString editableTextDisplayValue(uint16_t id) const;
    void setEditableTextTarget(uint16_t id) const { editableTextTarget = id; }
    uint16_t editableTextTargetId() const { return editableTextTarget; }
    QString path;
    QByteArray hash;
    flashlite::Swf swf;
    bool actionScript3 = false;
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
    // Sessions access each Movie on one execution thread. The immutable program
    // values keep repeated frame-script entries off the byte decoder hot path.
    // Retention is bounded because movies can contain many unique action blocks.
    mutable QHash<QByteArray, std::shared_ptr<const Avm1Program>> avm1Programs;
    mutable qsizetype avm1ProgramCacheBytes = 0;
    // Repeated access to a shared frame-script QByteArray can bypass whole-block hashing.
    struct Avm1ProgramHotEntry {
        const char *sourceData = nullptr;
        uint8_t swfVersion = 0;
        std::shared_ptr<const Avm1Program> program;
    };
    mutable std::array<Avm1ProgramHotEntry, 16> avm1ProgramHotCache{};
    QMap<uint16_t, Sound> sounds;
    QMap<uint16_t, VideoStream> videoStreams;
    QMap<uint16_t, QVector<QByteArray>> videoFrames;
    // Stream headers and their blocks are retained as a separate ordered
    // payload. Decoding/scheduling remains an audio-backend concern.
    QVector<Sound> streamSounds;
    QMap<uint16_t, QString> textAssets;
    QMap<uint16_t, QString> textContent;
    QMap<uint16_t, StaticText> staticTexts;
    QSet<uint16_t> editableTextAssets;
    QMap<uint16_t, QRectF> editableTextBounds;
    QMap<uint16_t, EditableTextLayout> editableTextLayouts;
    QMap<uint16_t, bool> editableTextBorders;
    QMap<uint16_t, bool> editableTextMultiline;
    QMap<uint16_t, bool> editableTextWordWrap;
    QMap<uint16_t, bool> editableTextReadOnly;
    QMap<uint16_t, bool> editableTextPassword;
    QMap<uint16_t, bool> editableTextUseOutlines;
    QMap<uint16_t, int> editableTextMaxLength;
    QMap<uint16_t, QString> editableTextVariables;
    /// Authored InitialText for bound fields. Kept separate from `textContent`,
    /// which reflects submitted edits, so re-instantiation always sees the
    /// definition's value like the reference player's text-field binding.
    QMap<uint16_t, QString> editableTextInitialValues;
    QMap<uint16_t, TextEditor> editableTextEditors;
    mutable uint16_t editableTextTarget = 0;
    QMap<uint16_t, QString> fontNames;
    QMap<uint16_t, bool> fontBold;
    QMap<uint16_t, bool> fontItalic;
    QMap<uint16_t, QVector<int>> fontGlyphAdvances;
    QMap<uint16_t, int> fontGlyphAscents;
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
    QMap<uint16_t, double> fontGlyphEmScales;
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
    QMap<uint16_t, QVector<TimelineSoundCue>> buttonSounds;
    QMap<uint16_t, QVector<ActionRecord>> clipActionRecords;
    QMap<uint16_t, QVector<ClipActionSet>> clipActionSets;
    QMap<uint16_t, QPair<QRectF, QRectF>> morphBounds;
    QMap<uint16_t, QPair<QVector<QPointF>, QVector<QPointF>>> morphEdges;
    QMap<uint16_t, QVector<MorphPath>> morphPaths;
    QMap<uint16_t, QPair<QVector<uint32_t>, QVector<uint32_t>>> morphEdgeStyles;
    QMap<uint16_t, QPair<QVector<QColor>, QVector<QColor>>> morphFillPalettes;
    QMap<uint16_t, QPair<QColor, QColor>> morphFillColors;
    QMap<uint16_t, MorphBitmapStyle> morphBitmapStyles;
    QMap<uint16_t, QMap<uint32_t, MorphBitmapStyle>> morphBitmapPalettes;
    QMap<uint16_t, QMap<uint32_t, MorphGradientStyle>> morphGradientPalettes;
    QMap<uint16_t, MorphLineStyle> morphLineStyles;
    QSet<uint16_t> placeholders;
    Timeline timeline;
    QVector<Scene> scenes;
    QMap<uint64_t, QString> frameLabels;
    QSet<uint64_t> frameAnchors;
    QMap<uint64_t, QVector<QByteArray>> frameScripts;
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
    QColor background = Qt::white;
    QMap<uint64_t, QColor> backgroundFrames;
    std::shared_ptr<StageQuality> stageQuality = std::make_shared<StageQuality>();
    /** Pixel comparisons can force point coverage without changing AVM state. */
    bool forcePointSampling = false;
    bool scripts = false, complete = true;
    size_t decodedBytes = 0, placements = 0, geometryRecords = 0;
    static std::unique_ptr<Movie> load(const QString &path);
    static std::unique_ptr<Movie> loadBytes(const QByteArray &bytes, QString virtualPath = {});
    QImage render(uint64_t tick, QSize size, int asset = -1,
                  const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                  const QVector<RuntimeRenderItem> &runtimeItems = {},
                  bool transparentBackground = false) const;
    // Resolve a decoded button state without coupling display/input code to
    // SWF record layout. State masks use up=1, over=2, down=4.
    uint16_t buttonStateCharacter(uint16_t buttonId, uint8_t stateMask) const;
    uint16_t buttonHitCharacter(uint16_t buttonId) const;
    void setButtonVisualState(uint16_t buttonId, uint8_t stateMask) const;
    uint8_t buttonVisualState(uint16_t buttonId) const { return buttonVisualStates.value(buttonId, 1); }
    void setButtonInstanceVisualState(const QString &instanceKey, uint16_t buttonId,
                                     uint8_t stateMask) const;
    uint8_t buttonInstanceVisualState(const QString &instanceKey, uint16_t buttonId) const {
        return buttonInstanceVisualStates.value(instanceKey,
                                                buttonVisualStates.value(buttonId, 1));
    }
    void setAllButtonVisualStates(uint8_t stateMask) const;
    /** Advance animated MovieClips embedded in the currently visible button state. */
    void advanceButtonVisualStates() const;
    uint16_t buttonAtPoint(
        uint64_t tick, QPointF point, QSize size,
        const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
        bool traceInput = false, QString *parentInstancePath = nullptr,
        QString *buttonInstanceKey = nullptr,
        const QVector<RuntimeRenderItem> &runtimeItems = {}) const;
    /** The placed button instance that a keyPress event reaches, if any.
     *
     * A keyPress is not positional, so it cannot reuse the hit-test walk: the
     * reference dispatches it down the display list instead, and its own words
     * describe the order ("Button and key events fire in render list order (low
     * depth to high depth)" and "KeyPress events are consumed by a single
     * instance"). An invisible instance filters the event out before its own
     * subtree is visited, and the subtree answers before the instance itself.
     */
    uint16_t buttonForKeyPress(
        uint64_t tick, int keyCode,
        const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
        QString *parentInstancePath = nullptr,
        const QVector<RuntimeRenderItem> &runtimeItems = {}) const;
    /** The ClipAction-carrying placements under a pointer, inside-out.
     *
     * `hoveredInstanceKey` answers the placement the pointer actually rests on,
     * which is not the same thing as the placements that carry handlers: the
     * reference keeps the object it recorded at press and compares that with the
     * hover at release to choose ClipEventRelease 0x800 over ClipEventRelease
     * Outside 0x1000 (core/src/player.rs:1785 `released_inside`), so an input
     * route needs the hover identity even for a placement with no ClipActions.
     * `frameOverrides` carries the bound placement matrices, which is what lets
     * a dragged instance still answer under a pointer that left its authored box.
     */
    QVector<ClipActionSet> clipActionsAtPoint(uint64_t tick, QPointF point, QSize size,
                                              const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                                              QString *hoveredInstanceKey = nullptr) const;
    /** Resolve the MovieClip or button under a stage-space point, front to back.
     *
     * `ignoredInstanceKey` excludes a dragged display subtree from the pick so
     * `_droptarget` can resolve the object beneath it. The returned key matches
     * the keys used by timeline bindings and runtime render items.
     */
    QString displayTargetInstanceKeyAtStagePoint(
        uint64_t tick, QPointF point,
        const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
        const QString &ignoredInstanceKey = {},
        const QVector<RuntimeRenderItem> &runtimeItems = {}) const;
    QRectF characterBounds(uint16_t id, uint64_t tick = 0,
                           const QString &instancePath = {}) const;
    bool characterContains(uint16_t id, uint64_t tick, QPointF point,
                          unsigned recursion = 0) const;
    QVector<QByteArray> frameScriptsAt(uint64_t frame) const;
    /** @return Zero-based frame index for a label, used by timeline indexing. */
    std::optional<uint64_t> frameIndexForLabel(const QString &label) const;
    /** @return One-based frame number for a label, matching AVM1 `_currentframe` and Ruffle. */
    std::optional<uint64_t> frameForLabel(const QString &label) const;
    void drawCharacter(QPainter &p, uint16_t id, uint64_t tick, unsigned recursion = 0,
                       QVector3D colorMul = {1, 1, 1}, QVector3D colorAdd = {0, 0, 0},
                       const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                       const QString &instancePath = {},
                       std::optional<double> morphRatio = {},
                       double alphaMul = 1., double alphaAdd = 0.) const;
    void drawTimeline(QPainter &p, const Timeline &t, uint64_t tick, unsigned recursion = 0,
                      QVector3D colorMul = {1, 1, 1}, QVector3D colorAdd = {0, 0, 0},
                      const QHash<QString, TimelineRenderOverride> *frameOverrides = nullptr,
                      const QString &instancePath = {},
                      double alphaMul = 1., double alphaAdd = 0.) const;
    QString summary() const;
    /** Serialize the decoded structure (timelines, placements, action blocks) for a debug dump. */
    QString structureDump() const;
    // Runtime/front-end integrations call this after replacing a display
    // resource or mutating an asset generation that may be cached.
    void invalidatePlacementCache() const {
        placementBitmapCache.clear();
        transformedBitmapCache.clear();
        transformedBitmapCacheOrder.clear();
        transformedBitmapCacheBytes = 0;
        characterBoundsCache.clear();
        placementCacheSourceHash.clear();
        placementCacheSize = {};
    }

  private:
    QSet<uint16_t> defined;
    mutable unsigned renderBudget = 0;
    mutable QHash<quint64, QImage> placementBitmapCache;
    // Composite bounds are often queried repeatedly by AVM1 _width/_height.
    // The cache is keyed by character/frame/instance path and invalidated with
    // button-state and asset changes through invalidatePlacementCache().
    mutable QHash<QString, QRectF> characterBoundsCache;
    // Reuse transformed texels across repeated instances instead of rescanning
    // a large source bitmap for each draw.
    mutable QHash<QString, QImage> transformedBitmapCache;
    mutable QStringList transformedBitmapCacheOrder;
    mutable qsizetype transformedBitmapCacheBytes = 0;
    mutable StageQuality::Mode placementCacheQuality = StageQuality::High;
    mutable QHash<uint16_t, uint8_t> buttonVisualStates;
    mutable QHash<uint16_t, uint64_t> buttonVisualFrameTicks;
    mutable QHash<QString, uint8_t> buttonInstanceVisualStates;
    mutable QHash<QString, uint64_t> buttonInstanceVisualFrameTicks;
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
