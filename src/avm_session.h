#pragma once
#include "avm2.h"
#include "input.h"
#include "movie.h"
#include "timer.h"
#include <QHash>
#include <QJsonObject>
#include <QImage>
#include <QPair>
#include <QPointF>
#include <QRectF>
#include <QSet>
#include <array>
#include <chrono>
#include <deque>
#include <future>
#include <functional>
#include <optional>
#include <vector>
namespace nsr {
namespace avm1_action_helpers { enum class Avm1ActionGroupResult; }
struct VmInstruction;
struct InputEvent {
    QString type;
    // Movie-space pointer coordinates are fractional (SWF twips are 1/20 px,
    // and recorded routes carry subpixel positions). Keep them as doubles from
    // the worker/replay boundary through hit testing and AVM event dispatch;
    // truncating here makes a recorded click land at 0,0 instead of its target.
    double x = 0.;
    double y = 0.;
    bool pressed = false;
    int modifiers = 0;
    // Whether this key event carries a typed character (`TextInput` in the
    // reference). The reference frontends decide per path: the desktop player
    // (../RuffleTrace/desktop/src/app.rs:283-297) emits `TextInput` only for
    // `ElementState::Pressed`, so a printable key's `keyPress` button handler
    // runs once per press; the probe worker (../RuffleTrace/core/examples/avm1_debug_worker.rs:582-591)
    // emits it for press AND release, which is probe-protocol behavior, not a
    // GUI one. Key releases from a GUI surface therefore must not set this flag,
    // or a `pause = !pause`-style `on keyPress` handler toggles back on release.
    bool hasTextInput = true;
};
enum class PauseReason { Startup, Runner, Game, Unsupported };
/** Optional counters used by the deterministic benchmark path. */
struct SessionExecutionMetrics {
    /** Enable counter updates; disabled during ordinary playback. */
    bool enabled = false;
    /** Count frame-clock iterations actually entered by AvmSession::advance. */
    uint64_t simulationTicks = 0;
    /** Count validated AVM1 records that reached runtime dispatch. */
    uint64_t avm1ActionDispatches = 0;
    /** Timeline refresh cost is measured only while execution metrics are enabled. */
    uint64_t timelineRefreshNanoseconds = 0;
    uint64_t timelineRefreshCalls = 0;
    uint64_t fullTimelineRefreshNanoseconds = 0;
    uint64_t subtreeTimelineRefreshNanoseconds = 0;
    uint64_t timelineSequenceAssignmentNanoseconds = 0;
    uint64_t timelineSequenceAssignmentCalls = 0;
    uint64_t timelineNamingTraversalNanoseconds = 0;
    uint64_t timelineNamingTraversalCalls = 0;
    uint64_t timelineRefreshWalkNanoseconds = 0;
    uint64_t timelineRefreshWalkCalls = 0;
    uint64_t timelineActivePlacementIndexNanoseconds = 0;
    uint64_t timelineActivePlacementIndexCalls = 0;
    uint64_t timelineChildCacheNanoseconds = 0;
    uint64_t timelineChildCacheCalls = 0;
    uint64_t timelineOnStageNanoseconds = 0;
    uint64_t timelineOnStageCalls = 0;
    /** Count authored placement entries examined while rebuilding active bindings. */
    uint64_t timelinePlacementEntriesScanned = 0;
    /** Count child slots visited by the timeline refresh sweeps. */
    uint64_t timelineChildEntriesVisited = 0;
    uint64_t rootNavigationRefreshNanoseconds = 0;
    uint64_t rootNavigationRefreshCalls = 0;
    /** Count gotos whose equivalent authored frames skipped display-list rebinding. */
    uint64_t timelineBindSkips = 0;
    uint64_t targetSessionFastPathHits = 0;
    uint64_t targetSessionFallbackSearches = 0;
    /** Per-opcode costs are collected only with NSR_PROFILE_AVM1_OPCODE_COSTS. */
    std::array<uint64_t, 256> avm1OpcodeNanoseconds{};
    std::array<uint64_t, 256> avm1OpcodeSamples{};
};
class AvmSession {
  public:
    AvmSession() = default;
    AvmSession(AvmSession &&) = default;
    AvmSession &operator=(AvmSession &&) = default;
    AvmSession(const AvmSession &) = delete;
    AvmSession &operator=(const AvmSession &) = delete;
    ~AvmSession();
    std::unique_ptr<Movie> movie;
    std::unique_ptr<NativeCompiler> compiler;
    CompileResult compilation;
    uint64_t tick = 0;
    /** Entries of this session's own AVM1 frame-action block, for the debug surface. */
    // The clip's `playing` at ITS turn in the host's AVM1 execution list for this player
    // frame, snapshotted before that visit's frame script can `Play` (0x06) it. Published as
    // `avm1.clip._root.clipPlayingAtExecPass` (mapped to `avm1.clip._levelN.*` for loaded levels),
    // matching RuffleTrace's diagnostic field set at the clip's own `run_frame_avm1` pass, which is
    // the guard `avm1_frame_entries` accrues under (`movie_clip.rs:454-470`).
    bool avm1ClipPlayingAtExecPass = true;
    uint64_t avm1FrameEntries = 0;
    /// Diagnostic only: the LAST WaitForFrame (0x8a) this session's clip answered, published under the
    /// same keys the instrumented reference answers (waitRan, waitSatisfied, waitFrameArg, waitFramesLoaded,
    /// waitHeaderFrames, waitSkipped), so a duel probe compares the decision and its inputs rather than
    /// inferring them. The reference compares frames_loaded >= min(exprIndex, header_frames) with exprIndex
    /// 1-based (docs/swf-spec-19.txt:1832-1838 names the operands UI16 and UI8, ../RuffleTrace swf/src/avm1/
    /// read.rs:396-401 reads them, core/src/avm1/activation.rs:2381-2399 compares, runtime.rs:675-682 skips
    /// decoded actions). These never feed emulation.
    bool avm1WaitRan = false;
    bool avm1WaitSatisfied = false;
    uint64_t avm1WaitFrameArg = 0;
    uint64_t avm1WaitFramesLoaded = 0;
    uint64_t avm1WaitHeaderFrames = 0;
    uint64_t avm1WaitSkipped = 0;
    uint64_t renderRevision = 0;
    /** Monotonic count of simulation frame-clock iterations for worker pacing. */
    uint64_t simulationFrameSequence = 0;
    /** Pending AVM1 FSCommand fullscreen request for the desktop host. */
    std::optional<bool> pendingFullScreenRequest;
    std::optional<bool> takeFullScreenRequest() {
        auto request = pendingFullScreenRequest;
        pendingFullScreenRequest.reset();
        return request;
    }
    /** Root tag count made available by incremental AVM1 preloading. */
    uint64_t avm1PreloadedRootTags = 0;
    bool avm1StartupRootFrameActionsRun = false;
    /** Live runtime-created clones (AVM1 `cloneSprite`), in creation order. The
        reference registers every placed clip in `clip_exec_list` and runs
        `run_frame_avm1` for each one once per player frame regardless of the
        stage's own clock (`../RuffleTrace/core/src/avm1/runtime.rs:510-524`), so
        refresh publishes each duplicate's authored-subtree playhead from this
        list instead of only when the placement recursion happens to reach it
        (SnakeMania's body duplicates keep walking after the stage parks). */
    QVector<std::weak_ptr<AvmObject>> avm1DynamicClones;
    SessionExecutionMetrics metrics;
    double speed = 1;
    QSize resolution{650, 550};
    bool paused = true, playable = false;
    // True when a validated SWF-specific serialized method plan was loaded
    // before compiling the current runtime. Assets always come from movie.
    bool compilationPlanLoaded = false;
    bool focused = true;
    std::chrono::steady_clock::time_point executionStart{};
    std::chrono::steady_clock::time_point avm1ClockStart{};
    bool pointerPressed = false;
    AvmObjectPtr avm1DraggedObject;
    QPointF pointerStagePosition;
    QPointF dragOffset;
    bool hasPointerStagePosition = false;
    /// Timeline instance key of the clip that owns the focused EditText field.
    QString focusedEditableTextParentKey;
    bool dragConstrained = false;
    QRectF dragBounds;
    uint16_t pointerButtonTarget = 0;
    QString pointerButtonParentPath;
    QString pointerButtonInstanceKey;
    uint16_t pointerButtonActionTarget = 0;
    QString pointerButtonActionParentPath;
    QString pointerButtonActionInstanceKey;
    QVector<ClipActionSet> pointerClipActionTargets;
    QString pointerClipActionKey;
    uint16_t pressedButtonTarget = 0;
    QString pressedButtonParentPath;
    // The ClipAction sets that answered the last press edge, kept in the hit
    // test's inside-out order. A release whose pointer has left the pressed
    // placement is not a new hit test: the reference replays the display list
    // it recorded at press for ClipEventReleaseOutside, which is the leg that
    // stops a clamped `startDrag` once the pointer runs past its bounds.
    QVector<ClipActionSet> pressedClipActionTargets;
    // The placement the pointer rested on when the press landed, by its instance
    // key. A release compares that identity with the hover at the release point to
    // pick ClipEventRelease 0x800 over ClipEventReleaseOutside 0x1000, so an
    // unconstrained drag that chased the pointer keeps answering the inside leg.
    QString pressedClipActionKey;
    PauseReason pauseReason = PauseReason::Startup;
    bool avm1TraceOpcodesRuntime = false;
    // Mirrors the reference's runtime `display_place_enable()` gate
    // (../RuffleTrace/core/src/logger.rs:146, read by `display_place_active()` at
    // :137 which also answers the `RUFFLE_TRACE_DISPLAY` env): a probe's
    // `{"command":"trace","what":"display"}` turns per-placement place/modify and
    // remove records on for the rest of the run, so duel logs can intersect the
    // display-list mutation lines the two engines made.
    bool avm1TraceDisplayRuntime = false;
    // Stable capability label used by the launcher, worker protocol, and
    // external corpus scanner. It distinguishes a usable runtime from a
    // renderable timeline that cannot execute gameplay.
    QString capabilityState() const;
    void open(const QString &path, bool compileNative = true);
    void openPreparedMovie(const QString &path, bool compileNative,
                           std::unique_ptr<Movie> preparedMovie,
                           std::chrono::steady_clock::time_point startedAt = {});
    void close();
    /** Enable execution counters on this session and its AVM2 runtimes. */
    void setExecutionMetricsEnabled(bool enabled);
    /** Return interpreted ABC opcode dispatches across session runtimes. */
    uint64_t avm2InstructionDispatchCount() const;
    QImage renderFrame(QSize size, int asset = -1,
                       bool transparentBackground = false,
                       unsigned levelDepth = 0) const;
    void advance(double seconds);
    /** Advance whole player frames without the seconds accumulator.
     *
     * Loaded-level crediting must credit a frame COUNT: converting frames back to seconds and
     * re-multiplying by the level's own frame rate drifts when the level's rate differs from
     * the host's (rabbitkiller's `_level10` answered 88/108 inside its 108-frame range against
     * the reference's 4). Presets the accumulator and lets the shared frame loop consume it. */
    void advanceFrames(uint64_t frames);
    void advanceAvm1LoadedLevels(uint64_t hostFrames);
    void appendDeferredLoadedLevelFrameScripts(bool afterPlayerPass = true);
    void dispatchAvm1TargetClipLoadEvents();
    void dispatchAvm1XmlLoadEvents();
    void finalizeAvm1LevelInstantiations();
    bool gotoLabel(const QString &label, bool play = false);
    void enqueueInput(InputEvent event) {
        if (!inputRecordPath.isEmpty())
            appendInputRecord(event);
        if (input.size() >= 1024)
            input.pop_front();
        input.push_back(std::move(event));
    }
    /** Opt-in input recorder/replay, mirroring the reference desktop player's
        `RUFFLE_TRACE_INPUT_LOG`: one JSON line per event carrying the monotonic
        simulation `frame` (the reference's `frames_advanced_total`, not the root
        playhead and not wall time — a laggy PC cannot desync a frame-based route),
        the event `type`, movie-space `x`/`y`/`pressed`, keyboard `modifiers`,
        and whether a key carries a separate text-input event. Replay accepts
        older records without the latter two fields.
        `NSR_RECORD_INPUT` names the file appended on every `enqueueInput`;
        `NSR_REPLAY_INPUT` loads a recorded route whose events re-fire at their
        recorded frames inside `advance`. The shared format makes a playthrough
        recorded on either engine replayable on both, which is what probe routes,
        duels, TAS-style replays and walkthrough guides ride on. */
    QString inputRecordPath;
    std::deque<std::pair<uint64_t, InputEvent>> replayQueue;
    void appendInputRecord(const InputEvent &event);
    void loadInputReplay(const QString &path);
    void drainReplayQueue();
    TimerScheduler::Id scheduleTimer(double delay, bool repeat, TimerScheduler::Callback callback) {
        return timers.schedule(delay, repeat, std::move(callback));
    }
    void cancelTimer(TimerScheduler::Id id) {
        timers.cancel(id);
    }
    std::deque<InputEvent> takeInput() {
        auto events = std::move(input);
        input.clear();
        return events;
    }
    void pause(PauseReason reason = PauseReason::Runner) {
        paused = true;
        pauseReason = reason;
    }
    void resume() {
        paused = false;
        pauseReason = PauseReason::Runner;
    }
    /**
     * Resume a timeline stopped by an authored AVM1 Stop. Stopped-root frames
     * keep advancing `avm1Clock` and restamp the root's explicit-frame refresh
     * origin, while the root playhead `tick` stays parked. Play must rewind
     * that refresh origin to the parked tick; otherwise the resumed root ignores
     * every frame whose session clock is still behind the last stopped refresh.
     * Moving the playhead itself to `avm1Clock` would instead fast-forward its
     */
    // True when the given action target is a loaded level's root clip, so a goto or Play belongs
    // to that level's activation instead of this session's. Engine: `../RuffleTrace core/src/avm1
    // /activation.rs:312-336` initialises `target_clip` to the pool's base clip and `:2131-2142
    // action_stop` stops that clip, which is why a Stop inside a level lands on `_level3.timer`
    // rather than on the stage (`avm1.clip._level2.frameEntries` 4-8 against NSR's 88-90).
    bool isLoadedLevelTarget(const AvmObjectPtr &target) const
    {
        if (!target)
            return false;
        for (const auto &levelEntry : avm1LoadedLevels)
            if (levelEntry.levelObject && levelEntry.levelObject == target)
                return true;
        return false;
    }
    // Preserve the root's parked playhead across the zero-time refresh that follows
    // authored Play. The session clock can continue while the stage root is stopped,
    // but the root's first resumed frame must still advance from its parked frame.
    void resumeFromAuthoredStop() {
        if (pauseReason == PauseReason::Game && !avm1ParentSession && avm1Root) {
            avm1Root->set("__timelineExplicitFrame", true);
            avm1Root->set("__timelineLastSessionTick", double(tick));
            avm1Root->set("__timelineResumeFrameSequence",
                          double(simulationFrameSequence));
        }
        paused = false;
        pauseReason = PauseReason::Runner;
    }
    void setFocus(bool value) {
        focused = value;
        if (!focused)
            avm1Input.clear();
    }
    void save(const QString &path) const;
    void restore(const QString &path);
    AvmValue avm2GlobalProperty(size_t runtime, const QString &name) const;
    AvmValue avm1GlobalProperty(const QString &name) const;
    QByteArray debugStateDigest() const;
    QJsonObject debugScalarState() const;
    std::vector<SoundEvent> takeSoundEvents();
    std::optional<long long> firstOpcodeLookupMs() const;
    // Execute the portable subset of AVM1 records used by frame, clip, and
    // button actions. Event binding supplies the record group at dispatch time.
    bool executeActionRecords(const QVector<ActionRecord> &records,
                              std::vector<AvmValue> inheritedConstantPool = {},
                              AvmObjectPtr target = {},
                              std::vector<AvmValue> *sharedStack = nullptr,
                              std::vector<AvmValue> *sharedRegisters = nullptr,
                              std::vector<AvmValue> *sharedConstantPool = nullptr,
                              unsigned callDepth = 0);
    void drainDeferredFrameScripts(bool includePostPlayerEntries = false,
                                   bool includeAfterChildPassEntries = false,
                                   uint64_t beforeRootTagOrder = UINT64_MAX,
                                   bool loadedLevelEntriesOnly = false,
                                   bool playerExecutionPass = false);
    uint64_t nextAvm1ClipExecutionSequence();
    uint16_t avm1PendingWaitSkips = 0;
    uint64_t lastQuietRefreshFrame = UINT64_MAX;
    bool quietRefreshAdvancedChildren = false;
    bool quietRefreshPointerPressed = false;
    uint16_t quietRefreshPointerButtonTarget = 0;
    QPointF quietRefreshPointerStagePosition;
    bool quietRefreshHasPointerStagePosition = false;

    // The frame the last script-free full re-bind painted, plus whether it advanced
    // children: a stopped playhead re-asks for the SAME visited frame every command, and the
    // reference rebuilds its display list once per frame entry, not once per visit (`../RuffleTrace
    // core/src/display_object/movie_clip.rs` `run_frame_avm1` increments `avm1_frame_entries` and
    // runs the frame only inside `if self.playing()`), so an equivalent re-ask must not fold the
    // whole list again (rabbitkiller's root parked at frame 8 rebuilt 90 times, costing 27 ms/frame
    // in debug-tmp/duel-rk-cost-profile.txt against the sweep's 1.2 ms).
    bool dispatchClipActions(uint32_t mask, int keyCode = -1);
    bool dispatchClipActions(const QVector<ClipActionSet> &sets, uint32_t mask,
                             int keyCode = -1, AvmObjectPtr target = {});

  private:
    /** Collect visible runtime placements in paint order for drawing and picking. */
    QVector<RuntimeRenderItem> runtimeRenderItems(const AvmObjectPtr &root) const;
    AvmSession *findLoadedAvm1LevelSession(int levelId);
    AvmSession *findAvm1TargetSession(const AvmObjectPtr &object);
    AvmObjectPtr currentAvm1Target();
    QPair<AvmObjectPtr, QString> resolveAvm1PathVariable(const QString &name);
    QPair<AvmSession *, QString> resolveAvm1RootVariable(const QString &name);
    void storeAvm1Variable(const QString &name, const AvmValue &value);
    AvmValue readAvm1Variable(const QString &name);
    void setAvm1ActionTarget(const AvmValue &target,
                            const AvmObjectPtr &baseExecutionTarget);
    AvmValue getAvm1DisplayProperty(const AvmObjectPtr &object, int index);
    void changeAvm1StageQuality(std::optional<StageQuality::Mode> requested);
    void setAvm1QualityProperty(int index, const AvmValue &value);
    AvmValue getAvm1DisplayTransformProperty(const AvmObjectPtr &object,
                                            int index);
    AvmValue getAvm1DisplayDimensionProperty(const AvmObjectPtr &object,
                                            int index);
    AvmValue getAvm1DisplayTimelineProperty(const AvmObjectPtr &object,
                                           int index);
    AvmValue getAvm1DisplayMetadataProperty(const AvmObjectPtr &object,
                                           int index);
    void setAvm1DisplayProperty(const AvmValue &target,
                                const AvmValue &indexValue,
                                const AvmValue &value,
                                const AvmObjectPtr &object,
                                double propertyIndex);
    AvmValue getAvm1Member(const AvmObjectPtr &object, const QString &name);
    void setAvm1Member(const AvmObjectPtr &object, const QString &name,
                       const AvmValue &value);
    std::shared_ptr<const Avm1Program> resolveAvm1ActionProgram(
        const QByteArray &source, uint8_t version);
    bool navigateAvm1Root(
        const AvmValue &frameValue, const std::vector<AvmValue> &arguments,
        bool play);
    uint64_t queueAvm1RootDestinationScript(uint64_t destination);
    void bindAvm1RootDestinationFrame(
        uint64_t destination, bool reuseBoundFrames, uint64_t gotoFromTick);
    std::optional<uint64_t> resolveAvm1RootDestination(
        const AvmValue &frameValue, const std::vector<AvmValue> &arguments);
    VmExecutionResult executeAvm1VmInstruction(
        const VmInstruction &instruction, const ActionRecord &record,
        const QByteArray &payload, uint8_t opcode, uint32_t currentOffset,
        const AvmObjectPtr &baseExecutionTarget,
        const QVector<ActionRecord> &records, qsizetype &index,
        std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
        std::vector<AvmValue> &constantPool);
    bool executeAvm1VmRuntimeOperation(
        const VmInstruction &instruction, const QByteArray &payload,
        uint32_t currentOffset, const AvmObjectPtr &baseExecutionTarget,
        std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
        std::vector<AvmValue> &constantPool,
        const std::function<AvmValue()> &pop);
    bool executeAvm1VmVariableOperation(
        const VmInstruction &instruction, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, uint32_t currentOffset);
    bool executeAvm1VmObjectOperation(
        const VmInstruction &instruction, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, uint32_t currentOffset);
    bool navigateAvm1Child(const AvmObjectPtr &target,
                           const AvmValue &frameValue, bool play,
                           const AvmObjectPtr &baseExecutionTarget);
    bool navigateAvm1LoadedLevel(
        AvmSession &loaded, int levelId, const QString &levelName,
        const QString &targetPath, const AvmObjectPtr &target,
        const AvmValue &frameValue, bool play);
    bool enterAvm1LoadedLevelDestination(
        AvmSession &loaded, int levelId, const QString &levelName,
        const AvmObjectPtr &target, uint64_t destination, bool play);
    bool navigateAvm1LoadedLevelAtCurrentFrame(
        AvmSession &loaded, const AvmObjectPtr &target, bool play);
    bool avm1LoadedLevelAlreadyEnteredThisHostFrame() const;
    bool navigateAvm1Sprite(
        AvmSession *targetSession, const AvmObjectPtr &target,
        const AvmValue &frameValue, bool play,
        const AvmObjectPtr &baseExecutionTarget, const QString &targetPath);
    bool enterAvm1SpriteDestination(
        AvmSession *targetSession, const Timeline &sprite,
        const AvmObjectPtr &target, uint16_t characterId,
        uint64_t destination, bool destinationClamped,
        bool reuseBoundFrames, uint64_t foldFromFrame,
        const AvmObjectPtr &baseExecutionTarget, bool play,
        const QString &targetPath);
    bool beginAvm1SpriteFrameEntry();
    uint64_t queueAvm1SpriteDestinationScripts(
        const AvmObjectPtr &target, uint64_t destination,
        bool destinationClamped, bool selfNavigationInline,
        const QVector<QByteArray> &destinationScripts,
        const AvmObjectPtr &baseExecutionTarget,
        bool fromChildTimelineAction);
    void bindAvm1SpriteDestinationFrame(
        const AvmObjectPtr &target, uint16_t characterId,
        uint64_t destination, bool reuseBoundFrames, uint64_t foldFromFrame,
        bool timelineAuthoredSeek, uint64_t destinationEntryOrder);
    void executeAvm1SpriteDestinationScriptsInline(
        const QVector<QByteArray> &destinationScripts,
        const AvmObjectPtr &target);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1HostFallbackGroup(
        const ActionRecord &record, const QByteArray &payload,
        const std::function<AvmValue()> &pop,
        const std::function<bool(const ActionRecord &)> &branch);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1GetUrlFallback(
        const ActionRecord &record, const QByteArray &payload);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1WaitForFrameFallbackGroup(
        uint8_t opcode, const QByteArray &payload,
        const QVector<ActionRecord> &records, qsizetype &index);
    void recordAvm1WaitForFrameObservation(uint16_t expressionIndex,
                                           uint16_t skippedCount);
    uint64_t avm1RootFramesLoaded() const;
    void advanceAvm1RootPreload();
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1DefineFunctionFallback(
        const ActionRecord &record, const QByteArray &payload,
        std::vector<AvmValue> &stack,
        const std::vector<AvmValue> &constantPool,
        const std::function<std::shared_ptr<const Avm1Program>(
            const QByteArray &, uint8_t)> &resolveProgram,
        const std::function<void(const QString &, const AvmValue &)> &storeVariable);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1DefineFunction2Fallback(
        const ActionRecord &record, const QByteArray &payload,
        std::vector<AvmValue> &stack,
        const std::vector<AvmValue> &constantPool,
        const AvmObjectPtr &executionTarget,
        const std::function<std::shared_ptr<const Avm1Program>(
            const QByteArray &, uint8_t)> &resolveProgram,
        const std::function<void(const QString &, const AvmValue &)> &storeVariable);
    bool executeAvm1OfflineRequestRuntimeGroup(
        const VmInstruction &instruction, const QByteArray &payload,
        const std::function<AvmValue()> &pop);
    bool executeAvm1WaitForFrameRuntimeGroup(
        const VmInstruction &instruction, const QByteArray &payload,
        const std::function<AvmValue()> &pop);
    bool executeAvm1TimelineRuntimeGroup(
        const VmInstruction &instruction, uint64_t actionTick,
        const std::function<AvmObjectPtr()> &currentTarget,
        const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    bool executeAvm1StopRuntimeOperation(
        const std::function<AvmObjectPtr()> &currentTarget,
        const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession);
    bool executeAvm1PlayRuntimeOperation(
        const std::function<AvmObjectPtr()> &currentTarget,
        const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession);
    bool executeAvm1FrameStepRuntimeOperation(
        uint8_t sourceOpcode, uint64_t actionTick,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    bool executeAvm1NavigationRuntimeGroup(
        const VmInstruction &instruction, const QByteArray &payload,
        const std::function<AvmValue()> &pop,
        const std::function<void(const AvmValue &)> &setTarget,
        const std::function<AvmObjectPtr()> &currentTarget,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    bool executeAvm1GotoLabelRuntimeOperation(
        const VmInstruction &instruction,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    bool executeAvm1SetTargetRuntimeOperation(
        const VmInstruction &instruction,
        const std::function<void(const AvmValue &)> &setTarget);
    bool executeAvm1GotoFrameRuntimeOperation(
        const VmInstruction &instruction,
        const std::function<AvmObjectPtr()> &currentTarget,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    bool executeAvm1GotoFrame2RuntimeOperation(
        const VmInstruction &instruction, const QByteArray &payload,
        const std::function<AvmValue()> &pop,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    bool executeAvm1DisplayPropertyRuntimeGroup(
        const VmInstruction &instruction, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, uint32_t currentOffset,
        const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget,
        const std::function<AvmValue(const AvmObjectPtr &, int)> &getProperty);
    bool executeAvm1VariableRuntimeGroup(
        const VmInstruction &instruction, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, uint32_t currentOffset,
        const std::function<AvmValue(const QString &)> &readVariable,
        const std::function<void(const QString &, const AvmValue &)> &storeVariable,
        const std::function<bool(const QString &)> &traceCollisionVariable,
        const std::function<bool(const QString &)> &traceLevelVariable,
        const std::function<bool(const QString &)> &traceVarMatch);
    bool executeAvm1VariableDefinitionRuntimeGroup(
        const VmInstruction &instruction, const std::function<AvmValue()> &pop,
        const std::function<void(const QString &, const AvmValue &)> &storeVariable);
    bool executeAvm1EnumerationRuntimeGroup(
        const VmInstruction &instruction, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop,
        const std::function<AvmValue(const QString &)> &readVariable);
    void pushAvm1Enumeration(std::vector<AvmValue> &stack,
                             const AvmValue &value, uint8_t sourceVersion) const;
    AvmValue executeAvm1FunctionBody(
        const std::shared_ptr<const Avm1Program> &program,
        const std::vector<AvmValue> &constantPool,
        const AvmObjectPtr &target, std::vector<AvmValue> *registers,
        const AvmObjectPtr &constructedThis,
        const std::function<void()> &bindParameters);
    void registerAvm1Function(
        const QString &name, const AvmCallablePtr &callable,
        std::vector<AvmValue> &stack,
        const std::function<void(const QString &, const AvmValue &)> &storeVariable);
    AvmCallablePtr createAvm1DefinedFunction(
        const QString &name, const std::vector<AvmValue> &constantPool,
        QStringList parameters,
        std::shared_ptr<const Avm1Program> bodyProgram);
    AvmCallablePtr createAvm1DefinedFunction2(
        const QString &name, const std::vector<AvmValue> &constantPool,
        const AvmObjectPtr &target, uint8_t registerCount, uint16_t flags,
        std::vector<QPair<uint8_t, QString>> parameters,
        std::shared_ptr<const Avm1Program> bodyProgram);
    bool executeAvm1MemberRuntimeGroup(
        const VmInstruction &instruction, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, uint32_t currentOffset,
        const std::function<AvmValue(const AvmObjectPtr &, const QString &)> &getMember,
        const std::function<void(const AvmObjectPtr &, const QString &, const AvmValue &)> &setMember);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1ActionCallFallbackGroup(
        uint8_t opcode, const QByteArray &payload,
        std::vector<AvmValue> &constantPool, unsigned callDepth, bool traceAvm1,
        const std::function<AvmValue()> &pop,
        const std::function<AvmObjectPtr(const QString &, const AvmObjectPtr &)> &resolveTarget,
        const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1ActionCallFrameScripts(
        AvmSession &callSession, const AvmObjectPtr &callTarget,
        const QVector<QByteArray> &scripts,
        std::vector<AvmValue> &constantPool, unsigned callDepth);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1ActionCallFrame(
        const AvmValue &argument, const QString &frameText,
        const AvmObjectPtr &callTarget,
        std::vector<AvmValue> &constantPool, unsigned callDepth,
        bool traceAvm1,
        const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1MethodCallFallbackGroup(
        uint8_t opcode, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, bool traceAvm1,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    std::optional<avm1_action_helpers::Avm1ActionGroupResult>
    executeAvm1BuiltinMethodCall(
        const QString &method, const AvmValue &receiver,
        const std::vector<AvmValue> &arguments,
        std::vector<AvmValue> &stack);
    std::optional<avm1_action_helpers::Avm1ActionGroupResult>
    executeAvm1KeyIsDownMethodCall(
        const QString &method, const AvmValue &receiver,
        const std::vector<AvmValue> &arguments,
        std::vector<AvmValue> &stack);
    std::optional<avm1_action_helpers::Avm1ActionGroupResult>
    executeAvm1MathMethodCall(
        const QString &method, const AvmValue &receiver,
        const std::vector<AvmValue> &arguments,
        std::vector<AvmValue> &stack);
    avm1_action_helpers::Avm1ActionGroupResult
    executeAvm1NonBuiltinMethodCall(
        const QString &method, const AvmValue &receiver,
        const std::vector<AvmValue> &arguments,
        std::vector<AvmValue> &stack,
        const std::function<bool(const AvmValue &,
                                 const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1FunctionCallFallbackGroup(
        uint8_t opcode, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, bool traceAvm1,
        const std::function<AvmValue(const QString &)> &readVariable);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1CallFunctionFallback(
        std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop, bool traceAvm1,
        const std::function<AvmValue(const QString &)> &readVariable);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1NewObjectFallback(
        std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop,
        const std::function<AvmValue(const QString &)> &readVariable);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1FunctionDefinitionFallbackGroup(
        const ActionRecord &record, const QByteArray &payload,
        std::vector<AvmValue> &stack, const std::vector<AvmValue> &constantPool,
        const AvmObjectPtr &executionTarget,
        const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram,
        const std::function<void(const QString &, const AvmValue &)> &storeVariable);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1WithFallbackGroup(
        const ActionRecord &record, const QByteArray &payload,
        std::vector<AvmValue> &stack, std::vector<AvmValue> &registers,
        std::vector<AvmValue> &constantPool, const AvmObjectPtr &executionTarget,
        const std::function<AvmValue()> &pop,
        const std::function<std::shared_ptr<const Avm1Program>(const QByteArray &, uint8_t)> &resolveProgram);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1DisplayListFallbackGroup(
        uint8_t opcode, const QByteArray &payload, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop,
        const std::function<AvmObjectPtr(const AvmValue &, const AvmObjectPtr &)> &resolveTarget);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1CloneSpriteFallback(
        const QByteArray &payload, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop,
        const std::function<AvmObjectPtr(const AvmValue &,
                                         const AvmObjectPtr &)> &resolveTarget);
    AvmObjectPtr createAvm1DynamicClone(
        const AvmObjectPtr &source, const AvmObjectPtr &parent,
        uint16_t character, const QString &instanceName, int32_t cloneDepth);
    void insertAvm1DynamicCloneAtDepth(
        const AvmObjectPtr &parent, const AvmObjectPtr &clone,
        const QString &instanceName, int32_t cloneDepth);
    void queueAvm1DynamicCloneInitialFrameScript(
        const AvmObjectPtr &clone, uint16_t character,
        AvmSession *cloneOwner = nullptr);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1RemoveSpriteFallback(
        const QByteArray &payload, std::vector<AvmValue> &stack,
        const std::function<AvmValue()> &pop,
        const std::function<AvmObjectPtr(const AvmValue &,
                                         const AvmObjectPtr &)> &resolveTarget);
    avm1_action_helpers::Avm1ActionGroupResult executeAvm1TimelineControlFallbackGroup(
        uint8_t opcode, uint64_t actionTick, bool currentActionIsRoot,
        const std::function<AvmObjectPtr()> &currentTarget,
        const std::function<AvmSession *(const AvmObjectPtr &)> &findTargetSession,
        const std::function<bool(const AvmValue &, const std::vector<AvmValue> &, bool)> &rootNavigation,
        const std::function<bool(const AvmObjectPtr &, const AvmValue &, bool)> &childNavigation);
    // Set on a session created by a local level load: its reported playhead counts the
    // player frames it ran (0 before its first frame) and its placement list lags that frame by
    // one, because the loading frame's clip execution list snapshot had not reached the clip.
    // Set on a level session during the host visit that INSTANTIATED it: the reference took that
    // frame's clip_exec_list snapshot BEFORE the new clip (runtime.rs:510-512), so an AVM1 `GotoFrame` +
    // `Play` aimed at the level in the SAME block leaves its playhead where instantiation left it and the
    // level only advances from its next processed player frame; `tests/fixtures/host-plays-level-
    // children.swf` pins `avm1.clip._level3.currentFrame` 1 at host tick 1 with `playing` 1 and `childCount`
    // 0 while NSR navigated it straight to 2 and bound its frame-2 child (debug-tmp/duel-levelphase-
    // trace.txt compare f1).
    bool avm1LevelInstantiatedThisVisit = false;
    bool avm1FirstLevelFramePending = false;
    bool levelSession = false;
    bool avm1TargetClipSession = false;
    struct Avm1LoadedLevel {
        struct PendingLoad {
            std::future<std::unique_ptr<Movie>> movie;
            QString sourcePath;
            uint64_t carriedFrameEntries = 0;
            bool replacement = false;
            std::chrono::steady_clock::time_point clockStart;
            uint64_t elapsedBaseMs = 0;
            bool traceOpcodes = false;
            AvmObjectPtr targetObject;
            QString targetPath;
        };
        std::shared_ptr<PendingLoad> pending;
        std::shared_ptr<AvmSession> session;
        AvmObjectPtr levelObject;
        AvmObjectPtr targetObject;
        QString targetPath;
        QHash<int, int> soundIds;
        QHash<int, int> streamIds;
        bool targetClip = false;
        bool targetClipLoadEventPending = false;
        // Vanilla Ruffle keeps a loaded level at frame 0 with its frame-1 tags unapplied and
        // the stage never auto-advances it (core/src/avm1/runtime.rs:510 walks the clip
        // execution list, not stage children), so its artwork stays invisible until an
        // action script seeks that level. Mirror that gate: composite only after the
        // host timeline navigated into the level at least once.
        bool navigated = false;
        // The clip a level load instantiates joins the clip execution list mid-frame
        // (`core/src/avm1/loader.rs:1791` -> `core/src/display_object/movie_clip.rs:2767 post_instantiation`),
        // and `core/src/avm1/runtime.rs:512` already iterated a snapshot without it, so the
        // loading frame does not run the level too: consume one host advance before its clock
        // starts. rabbitkiller's `_level2`/`_level3` then sit at frame 1, as the reference reports.
        int advanceSkip = 0;
        // Host player-frame sequence this level clip was last credited at. The reference runs
        // a level clip once per player frame the HOST actually processed
        // (`../RuffleTrace/core/src/player.rs:559 tick` loop, `:579 frames_advanced_total` and
        // `../RuffleTrace/core/src/avm1/runtime.rs:510` clip_exec_list walk), never per nominal
        // elapsed frame, so a level may only advance the host frames still uncredited.
        uint64_t lastHostSequence = 0;
        uint64_t lastNavigationEntryHostSequence = 0;
        // True while a REPLACED level is still the fresh clip replace_with_movie just built (`../RuffleTrace
        // core/src/avm1/loader.rs:1794`, which resets that clip's current frame to 0 at movie_clip.rs:391-404):
        // the loading host frame's clip_exec_list snapshot had already passed it (runtime.rs:512), so its display
        // list is not attached yet and the debug walk answers no children and a zero bounds pair. The gate fixture
        // host-regeturl-wait-frame-level-demo.swf pins _level3.childCount 0 and _level3.width/_level3.height 0 at
        // _level3.currentFrame 0 while _level3.frameEntries still climbs to 4, rabbitkiller's empty _level2 at
        // first_div=48. A FIRST load leaves this false, which is what lets host-regeturl-level-playing-demo answer
        // _level3.width/_level3.height 40 at its first host tick (debug-tmp/sweep-levelids4.txt).
        bool replacementFresh = false;
        /// Player-wide execution-list position assigned when GetURL creates this level clip.
        uint64_t executionSequence = 0;
    };
    struct TimelineParentCache {
        std::weak_ptr<AvmObject> parent;
        uint64_t childRevision = 0;
        QHash<QString, std::weak_ptr<AvmObject>> byInstanceKey;
        QHash<const AvmObject *, size_t> childOrder;
        QVector<std::weak_ptr<AvmObject>> dynamicClones;
        QVector<std::weak_ptr<AvmObject>> fallbackChildren;
        QVector<std::weak_ptr<AvmObject>> activeChildren;
        QVector<std::weak_ptr<AvmObject>> namedAliasChildren;
        QVector<std::weak_ptr<AvmObject>> timelineNamingCandidates;
    };
    struct Avm1PendingXmlLoad {
        AvmObjectPtr document;
        bool success = false;
        qint64 byteLength = 0;
        uint64_t dueFrame = 0;
    };
    bool loadAvm1Level(int level, const QString &url);
    bool loadAvm1TargetClip(const QString &url, const AvmObjectPtr &target);
    void unloadAvm1TargetClip(const AvmObjectPtr &target);
    bool loadAvm1Xml(const AvmObjectPtr &document, const QString &url);
    bool loadAvm1Variables(const QString &url, const AvmValue &target);
    void pollAvm1LevelLoads();
    void completeAvm1LevelLoads();
    void waitForAvm1LevelLoadTasks();
    void unloadAvm1Level(int level);
    /// Resolve an AVM1 target path with the same rules ActionGetTarget uses, so
    /// text-field variable bindings and script target paths share one parser.
    AvmObjectPtr resolveAvm1TargetObject(const AvmValue &target,
                                         const AvmObjectPtr &contextTarget);
    /// Bind a placement's instance name in its parent clip's scope. A script
    /// variable of the same name shadows the alias, so the binding replaces only
    /// an empty slot or an earlier instance alias.
    void bindAvm1InstanceName(const AvmObjectPtr &parent,
                              const QString &name,
                              const AvmObjectPtr &child);
    /// Bind the authored timeline descendants of a newly instantiated AVM1 clip.
    void bindAvm1TimelineSubtree(const AvmObjectPtr &parent,
                                 uint16_t characterId);
    void instantiateAvm1DynamicCloneSubtree(const AvmObjectPtr &clone,
                                            uint16_t characterId);
    /// Split a DefineEditText VariableName into its owning object and property,
    /// as the reference's AVM1 variable-path binding does.
    QPair<AvmObjectPtr, QString> resolveAvm1TextFieldBinding(
        const AvmObjectPtr &scope, const QString &variableName);
    /// Drop per-session timeline binding caches when the loaded movie changes or closes.
    void clearTimelineCaches();
    /// Initialize an absent bound variable from the field's authored InitialText
    /// at instantiation, without overwriting a value already set by a script.
    void initializeAvm1EditTextVariable(const AvmObjectPtr &scope, uint16_t characterId);
    /// Write an accepted editor change back through the focused field's AVM1 binding.
    void syncFocusedEditableTextVariable();
    /// Map a stage pointer through a clip's full placement chain into its local space.
    QPointF avm1StagePointToLocal(const AvmObjectPtr &object,
                                  const QPointF &stagePoint) const;
    /// Map a stage pointer into the dragged clip's parent space for AVM1 StartDrag.
    QPointF avm1PointerInParentSpace(const AvmObjectPtr &object,
                                     const QPointF &stagePoint) const;
    void updateAvm1DraggedObject();
    /// Whether a goto between two timeline positions can keep its bound display list.
    /// Equivalent placements still move the playhead and queue the destination frame
    /// script; only the recursive bind is skipped.
    bool timelineGotoBindEquivalent(const Timeline &timeline, uint64_t fromFrame,
                                    uint64_t toFrame) const;
    /// Whether a timeline clip and every timeline-owned ancestor remain placed under a root.
    bool timelineClipReachableFromRoot(const AvmObjectPtr &clip,
                                       const AvmObjectPtr &root) const;
    void refreshBoundTimeline(uint64_t frame, bool executeFrameScripts = true,
                              const AvmObjectPtr &onlySubtree = {},
                              bool advanceChildren = true,
                              bool queueFrameScripts = false,
                              uint64_t foldFromFrame = UINT64_MAX,
                              bool publishDynamicClones = false,
                              bool deferFrameScriptDrain = false,
                              bool suppressPlacedEntryQueue = false);
    bool runFrameScript(uint64_t frame, bool playerFrameEntry = true,
                        bool executeFrameActions = true);
    bool dispatchAvm1TimelineClipActions(uint32_t mask, int keyCode = -1);
    uint64_t avm1ElapsedMilliseconds() const;
    /// Next AVM1 random draw in AVM reference form: a non-negative 31-bit value.
    uint32_t avm1RandomDraw();
    void queueFrameSounds(uint64_t frame, bool includeRootTimeline = true);
    void queueSpriteFrameSounds(const AvmObjectPtr &clip, const Timeline &sprite,
                                uint64_t frame, bool clamped = false);
    void queueButtonSounds(uint16_t buttonId, int transition);
    double fractional = 0;
    std::deque<InputEvent> input;
    QHash<QString, AvmValue> avm1Globals;
    QSet<QString> avm1RootVariableNames;
    InputState avm1Input;
    QHash<const AvmObject *, std::shared_ptr<TimelineParentCache>> timelineParentCaches;
    std::vector<QHash<QString, AvmValue>> avm1LocalScopes;
    std::vector<AvmObjectPtr> avm1WithScopes;
    std::vector<std::optional<AvmValue>> avm1FunctionReturns;
    bool avm1FunctionCallSucceeded = true;
    unsigned avm1NavigationDepth = 0;
    unsigned avm1ActionExecutionDepth = 0;
    /// Identifies the current top-level action-record sequence so a placement
    /// stamped inside a running seek sequence can dedup its pending frame-1 entry.
    uint64_t avm1ActionSequenceId = 0;
    /// True while the running action records come from a timeline frame script
    /// (a clip's own DoAction) or the sequence-end drain, not from a button/clip
    /// event dispatch: the seeked-placement entry stamp only queues for seeks
    /// authored by timeline scripts (the room-manager nav fixture proves button
    /// navigation must not queue descendant frame-1 entries).
    bool avm1TimelineScriptSource = false;
    // Root frame actions and ancestor-seeked child entries share ONE queue so the
    // sequence-end drain keeps the order in which their gotos were authored. The
    // reference queues both on its action queue (a child seek followed by a root
    // goto runs the child's Stop before the root's DoAction), and reversing the two
    // families made leo56's exit click play the root's front-room Leo animation
    // after the child's exit-frame stops instead of before them.
    struct DeferredFrameScript
    {
        enum class Kind
        {
            Root,
            Clip,
            Level
        };
        Kind kind = Kind::Root;
        uint64_t order = 0;
        /** Player-wide AVM1 clip-list position; newer entries run first. */
        uint64_t executionSequence = 0;
        /** Entry emitted by an ordinary AVM1 player-frame pass. */
        bool playerExecutionPass = false;
        /** Action target that queued this Goto, for FIFO ordering within one action. */
        AvmObjectPtr navigationActionSource;
        /** Goto destination belongs to the player-pass tail, after regular entries. */
        bool playerPassDestinationEntry = false;
        /** First-frame placement entry tied to one Goto's bound destination cohort. */
        uint64_t playerPassDestinationParentOrder = 0;
        /** Destination-frame entries born before its DoAction keep their place ahead of it. */
        bool playerPassDestinationChildBeforeParent = true;
        /** Authored placement path within the destination frame, for sibling tie-breaks. */
        std::vector<uint64_t> playerPassDestinationPlacementPath;
        /** The queued entry belongs to a placement newly created in this pass. */
        bool freshPlacementEntry = false;
        uint64_t rootFrame = 0;
        int levelId = 0;
        AvmSession *targetSession = nullptr;
        AvmObjectPtr target;
        uint32_t frameIndex = 0;
        /// Placement-frame birth of a seeked child entry, when the entry came from the
        /// destination display-list bind rather than the seek itself.
        uint64_t placementBirth = 0;
        /// Clip whose timeline owns that placement. A nested child's birth is local to
        /// its own parent sprite and must not be compared with a seek on an ancestor.
        AvmObjectPtr placementOwner;
        bool hasPlacementBirth = false;
        /// Action clip and frame responsible for this nested navigation.
        AvmObjectPtr navigationActionTarget;
        uint64_t navigationActionFrame = 0;
        /// Root-frame tag order for an entry nested under a top-level placement.
        /// The root destination DoAction can precede or follow that placement.
        uint64_t rootPlacementBirth = 0;
        uint64_t rootPlacementTagOrder = 0;
        /// Earliest root DoAction tag in a queued destination frame.
        uint64_t rootFrameActionTagOrder = 0;
        /// Loaded-level goto entries follow the player's full clip execution pass.
        bool afterPlayerPass = false;
        /// A loaded-level dynamic clone's first-frame action belongs to the
        /// host player's shared action queue, not the level-local queue.
        bool deferToHostPlayerQueue = false;
        /// A loaded clip's goto destination runs after the host's ordinary child pass,
        /// but before the host root's frame actions.
        bool afterChildPass = false;
        /// Some level-root scripts are deferred after their player entry was already
        /// credited in the loaded session's frame pass.
        bool countPlayerFrameEntry = true;
        uint64_t frameTagOrder = 0;
    };
    /** Holds loaded-level clip entries until the host's clip pass has been queued. */
    QVector<DeferredFrameScript> avm1DeferredLoadedLevelFrameScripts;
    static void reorderAvm1GotoBindEntries(
        QVector<DeferredFrameScript> &queue, uint64_t destinationEntryOrder,
        uint64_t destinationFrame, const AvmObjectPtr &target);
    bool avm1DrainingDeferredFrameScripts = false;
    /** True while the active action records belong to a clip selected in the player pass. */
    bool avm1ExecutingPlayerPassEntry = false;
    /** Keeps player-pass entries queued until loaded levels and host clips are collected. */
    bool avm1CollectingPlayerPassEntries = false;
    bool avm1ExecutingDeferredLoadedLevelRootFrame = false;
    /** Holds the frame-script queue until this refresh binds its newly placed children. */
    bool avm1DeferFrameScriptDrain = false;
    /** Queues loaded-level clip entries for the host's shared frame-entry drain. */
    bool avm1DeferLoadedLevelFrameScriptsToHostPass = false;
    /** Queues this refresh's frame entry instead of running it inline. */
    bool avm1ForceQueueFrameEntry = false;
    // A navigation-driven run counts its frame entry even when the SAME host block's Stop already
    // cleared the clip's `playing` flag: `RuffleTrace core/src/display_object/movie_clip.rs:1427 go
    // toAndPlay` and `:1413/:1431 gotoAndStop` both `run_goto(context, ...)` the destination frame,
    // and the entry counter lives inside the `if self.playing()` method (next_frame_avm1), so the go
    // to itself records the entry regardless of the flag. The three loaded-level gates measure this
    // one host command after the block: `host-extra-stop-after-nav-demo` answers `avm1.clip._level3.
    // frameEntries` 1 against NSR's 0 (`debug-tmp/lvl-audit`, `debug-tmp/extra-nav-audit4`), while
    // `host-walk-order-level-stop-demo` answers 1 and `host-regeturl-level-demo` answers 1.
    bool avm1ForcedFrameEntry = false;
    // A `GetURL` that REPLACES an occupied `_levelN` swaps that clip without giving it another
    // frame entry in the loading pass: the reference schedules the load (activation.rs:1284-1310) and
    // this host frame's clip execution-list snapshot had already passed the new clip (runtime.rs:512),
    // and its deferred frame-1 action is that level's sole entry for the frame.
    // A loaded level clip is one entry per HOST player frame while its own `playing` flag holds:
    // `menu-loop-level-reload-demo.swf` answers `avm1.clip._level3.frameEntries` 8 over eight host ticks
    // with `_level3.playing` 1, `host-regeturl-level-demo.swf` answers 1 because its level stops at its
    // own Stop, and rabbitkiller answers 4-8 - while NSR's level session credits once per its OWN credit
    // (`it->session->advanceFrames(credit)` at src/avm_session_playhead.cpp:933), answering 9, 4 and 91. This
    // remembers the host sequence that already credited the level so extra credits in the same host frame
    bool avm1LevelEntryCreditedThisHost = false;
    uint64_t avm1LevelEntryHostSequence = 0;
    /** Queues first-frame entries of children whose playheads start during a goto bind. */
    bool avm1GotoBindEntryQueue = false;
    QVector<DeferredFrameScript> avm1DeferredFrameScripts;
    uint64_t avm1DeferredFrameScriptOrder = 0;
    /// Worker `goto <label>` calls do not run inside an action-record sequence. The
    /// reference still queues the destination clip's DoAction on its action queue,
    /// where the next player frame drains it before entering the frame. Keep those
    /// root entries separately so they cannot be drained by an unrelated action.
    QVector<uint64_t> avm1PendingLabelGotoFrames;
    /** Monotonic AVM1 clip-instantiation order; the reference prepends new clips to its execution list. */
    uint64_t avm1ClipExecutionSequence = 0;
    uint64_t avm1DynamicCloneOrder = 0;
    /// Preserved execution-list position of the placeholder replaced by a loaded level movie.
    uint64_t avm1PendingLevelExecutionSequence = 0;
    uint64_t avm1Clock = 0;
    /// Tracks a root Stop until its first advancing frame after Play, so new
    /// children bound from an input-only resume pass get their frame-1 entry.
    bool avm1RootStoppedSinceLastResume = false;
    uint64_t avm1ElapsedBaseMs = 0;
    /// AVM1 GetTime clock, restored as elapsed time plus time since restore.
    uint64_t avm1ReadClockMilliseconds();
    /// Original AVM1 seed for portable seed-plus-draw-count checkpoints.
    uint32_t avm1RandomSeed = 0;
    /// Current avmplus 32-bit `u_value`, advanced once per draw.
    uint32_t avm1RandomState = 0;
    /// Number of draws from the Player-wide AVM1 generator.
    uint64_t avm1RandomDrawCount = 0;
    AvmObjectPtr avm1Root;
    AvmObjectPtr avm1ExecutionTarget;
    QHash<QString, AvmObjectPtr> avm1TimelineInstances;
    QSet<QString> avm1InstanceNames;
    /// Player-wide counter behind the `instanceN` handle an unnamed movie-clip placement gets, so
    /// an unnamed level still answers a target path and keeps its own debug-state path.
    unsigned avm1InstanceCounter = 1;
    AvmObjectPtr avm1KeyObject;
    AvmObjectPtr avm1MathObject;
    QString avm1TargetPath = QStringLiteral("_root");
    bool avm1CurrentActionIsRoot = true;
    std::vector<std::unique_ptr<Avm2Interpreter>> avm2Runtimes;
    std::vector<SoundEvent> timelineSoundEvents;
    QSet<uint16_t> activeTimelineStreams;
    void queueAvm1TimelineStreamStops(const AvmObjectPtr &target);
    void queueAvm1TimelineStreamStopsSubtree(const AvmObjectPtr &target);
    QHash<int, Avm1LoadedLevel> avm1LoadedLevels;
    std::vector<Avm1PendingXmlLoad> avm1PendingXmlLoads;
    int nextAvm1TargetClipLoadId = -1;
    std::vector<std::shared_future<void>> avm1LevelLoadTasks;
    // A locally loaded AVM1 level can address the host movie with `_level0/:var`.
    AvmSession *avm1ParentSession = nullptr;
    QHash<QString, TimelineRenderOverride> timelineFrameOverrides;
    TimerScheduler timers;
    mutable uint64_t profileFrameCount = 0;
    mutable uint64_t profileRenderCount = 0;
};
} // namespace nsr
