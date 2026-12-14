#pragma once

#include "camera/FramePhaseLock.hpp"
#include "camera/ModeLadder.hpp"
#include "camera/SustainedFps.hpp"
#include <apertar/core/Types.hpp>
#include "util/ClipName.hpp"
#include "util/RecordingDropWarning.hpp"

#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <functional>
#include <memory>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace apertar {

// What the running (or last) take tells get_state: its folder name, and for a take with start_us the slots of its
// first and last frame (design 6.2). The session writes it; reads need no controller lock.
struct TakeInfo {
    static constexpr int64_t kNone = INT64_MIN;
    std::atomic<int64_t> firstSlot{kNone};
    std::atomic<int64_t> lastSlot{kNone};
    mutable std::mutex nameMutex;
    std::string clipName;
    void begin(const std::string &name)
    {
        firstSlot.store(kNone);
        lastSlot.store(kNone);
        std::lock_guard<std::mutex> lock(nameMutex);
        clipName = name;
    }
};
struct TakeSnapshot {
    std::optional<int64_t> firstSlot;
    std::optional<int64_t> lastSlot;
    std::string clipName;
};
// The optional fields of record_start (design 6.2). All unset = a take as before: frame 0 is the first frame after
// the gate arms, the folder is named from the template, the timecode is today's.
struct TakeOptions {
    int64_t startUs = 0;          // the first frame is the first with SensorTimestamp >= startUs (CLOCK_MONOTONIC, us)
    int64_t stopUs = 0;           // armed at the start: no frame at or after it is recorded
    std::string clipName;         // the folder name verbatim, made with an exclusive create_directory
    bool hasTcOffset = false;     // tcOffsetUs given: timecode = slot time + tcOffsetUs
    int64_t tcOffsetUs = 0;
    bool twoCameras = false;      // cam1 is configured: the {cam} rule applies to a template-made name
    std::string unsyncedReason;   // not empty: the take is NOT SYNCED from its first frame (slots.txt, journal)
    TakeInfo *info = nullptr;     // set by the controller
};

class CameraController {
public:
    using EventCallback = std::function<void(const std::string &)>;
    using PreviewCallback = std::function<void(PreviewFrameDescriptor)>;
    using AudioLevelCallback = std::function<void(int)>;
    struct StillExposureStatus {
        bool active = false;
        double remainingSeconds = 0;
    };
    struct MediaWriteStatus {
        bool pending = false;
        uint64_t revision = 0;
    };
    // One sensor mode as libcamera configured it in the startup probe.
    struct SensorMode {
        std::string format;         // e.g. "SRGGB12_CSI2P"
        uint32_t bitDepth = 0;
        Resolution size{};
        bool clearHdr = false;      // listed with wide_dynamic_range on
        double maxFps = 0;          // from FrameDurationLimits after configure()
        std::string crop;           // ScalerCropMaximum, sensor pixels
        uint32_t binning = 0;       // 0 = unknown; see SensorBinning
        std::string binningSource;  // "driver", "inferred" or "unknown"
    };
    // Binning of a configured mode. "driver": the driver's crop rectangle says it (crop width
    // over output width). "inferred": the driver gives no window (crop = output size, or none),
    // so it is guessed from the active area's width. "unknown": nothing to go on.
    struct SensorBinning {
        uint32_t factor = 0;
        std::string source = "unknown";
        std::string crop;           // ScalerCropMaximum, empty if the pipeline has none
    };

    using TakeInfo = apertar::TakeInfo;
    using TakeSnapshot = apertar::TakeSnapshot;
    using TakeOptions = apertar::TakeOptions;

    CameraController(EventCallback eventCallback, PreviewCallback previewCallback);
    ~CameraController();

    // --camera (src/camera/CameraPort.hpp): "" or cam0 = the primary, any other value a secondary. Process-wide; call it
    // before start().
    static void selectCamera(const std::string &value);
    bool start(const std::string &mediaRoot, bool simulateCamera);
    void stop();
    bool enterStandby();
    bool wakeFromStandby();

    bool setResolution(Resolution resolution);
    bool setFps(double fps);
    // A ramping take with Dynamic resolution on: is this FPS above what the running mode holds, and held by another? Then the app ends the take,
    // sets the FPS (the camera moves to that mode) and starts the next take: a new clip at the step.
    bool ladderStepInTake(double fps) const;
    bool setIso(uint32_t iso);
    bool setIsoAuto(bool enabled = true); // false: lock at the gain in use
    bool setShutterUs(uint32_t shutterUs);
    bool setShutterAuto();
    bool setExposureCompensation(double ev);
    bool setExposureMetering(const std::string &mode);
    bool setStillExposureMode(bool photoMode, bool longExposure, double timelapseIntervalSeconds = 0);
    bool setWhiteBalanceKelvin(uint32_t kelvin);
    bool setWhiteBalanceAuto();
    bool setRecordingFormat(RecordingFormat format);
    bool setCdngCompression(CdngCompression compression);
    bool setCdngLog(CdngLog log);
    bool setLossyDngRatio(LossyDngRatio ratio);
    bool setProresProfile(ProresProfile profile);
    bool setProresColorProfile(ProresColorProfile profile);
    bool setCdngPreviewColorProfile(ProresColorProfile profile);
    bool setTuningFile(const std::string &path);
    bool setRawBitDepth(uint32_t bitDepth);
    bool setClearHdr(bool enabled);
    bool setHdrThresholdHigh(uint32_t value);
    bool setHdrThresholdLow(uint32_t value);
    bool setHdrBlend(uint32_t value);
    bool setHdrGainAdder(uint32_t value);
    bool setH264Resolution(Resolution resolution);
    bool setTimecodeMode(TimecodeMode mode);
    bool setConformFps(double fps);
    // The clip name template (src/util/ClipName.hpp). Refused while recording. `stored` gets the normalised
    // template (a missing {clip} is appended); on failure lastError() names the problem.
    bool setClipNameTemplate(const std::string &value, std::string *stored = nullptr);
    // The name the NEXT clip would get with `value` (the saved template when empty), real counter and clock.
    // No side effects; false with `error` set when the template is invalid.
    bool previewClipName(const std::string &value, std::string *example, std::string *error) const;
    // The names in the media root, as the media watcher last listed them. The clip_name_example field is
    // computed from these, so settings() never touches the medium.
    void setClipFolderNames(std::set<std::string> names);
    // The two names of a take with cam1 configured (dual-sensor design 6.2 step 2): one clip number, the lowest free under
    // both, with {cam} in both. `partner` is cam1's side (cam1names::partnerFrom), `wallMicros` the take's wall-clock
    // instant. With `templateText` empty the saved template is used. No side effects.
    apertar::clipname::TwoNames twoCameraClipNames(const apertar::clipname::PartnerNaming &partner, int64_t wallMicros,
                                                   const std::string &templateText = std::string()) const;
    bool setFpsPhaseLock(bool enabled);
    bool setMediaTrimEnabled(bool enabled);
    bool setPreviewTdn(bool enabled);
    bool setStopOnDroppedFrame(bool enabled);
    // Called once per take, at the first dropped frame, from the writer or copy thread: lock-free and quick. Set before any take.
    void setDroppedFrameHook(std::function<void()> hook) { droppedFrameHook_ = std::move(hook); }
    // The tuning file libcamera really loaded (the user's pick, or its copy without tdn, or a derived colour file).
    std::string activeTuningFile() const;
    bool setFpsSpeedRamp(bool enabled, bool keepExposure, bool stretchAudio, bool returnAfter);
    // Dynamic resolution. Any of modes / enable_mode / disable_mode / enabled / tdn (keep or off_in_4k) / aspects / order (auto or
    // manual: the saved order of modes is the order of use); dryRun only validates. modes is the long form
    // (WIDTHxHEIGHT:BITS:hdr|sdr[:UPTO[:COMPRESSION[:LOG]]]; empty or auto = suggested). Fills the
    // get_mode_ladder JSON in *json; false with *error when refused (in a take, or errors). aspects is the
    // WebUI's aspect filter ("16:9,2.39:1", "" = All), kept unless given. Alone it changes only that filter:
    // saved in a take too, with no check or apply (a filter unchanged from Core's copy saves nothing);
    // refused for a bad label. The ladder is saved in camera_settings.conf with the other settings.
    bool setModeLadder(const std::optional<std::string> &rungs, std::optional<bool> enabled,
                       const std::optional<std::string> &enableMode, const std::optional<std::string> &disableMode,
                       const std::optional<std::string> &aspects, const std::optional<std::string> &tdn,
                       const std::optional<std::string> &order, bool dryRun, std::string *json, std::string *error);
    std::string modeLadderJson() const;
    // The storage and the switches the known limits depend on, pushed by the application when they change
    // (the camera itself reads TDN, phase lock, Log and the split). An event goes out when they change.
    void setLadderContext(const sustained::Context &context);
    // A preset that names a mode (namesMode) must be the one the ladder would pick for its FPS;
    // one that names none follows the ladder. False with *error otherwise.
    bool applyLadderToPreset(CaptureSettings &settings, bool namesMode, std::string *error) const;
    bool setAutofocusMode(AutofocusMode mode);
    bool autofocusOnce();   // one autofocus scan, then the lens holds (lens_autofocus, set_lens autofocus=once)
    bool setLensPosition(double inverseDistance);   // manual focus through libcamera's AF; false: write the board
    bool setAutofocusRange(AutofocusRange range);
    bool setAutofocusSpeed(AutofocusSpeed speed);
    bool setAutofocusWindow(double x, double y, double width, double height);
    bool applyCapturePreset(const CaptureSettings &settings, const std::function<bool()> &commitUi = {});
    bool checkRecordingFailure();
    bool flagMediaFault(const std::string &message, bool mediumGone);
    std::string recordingFaultName() const;
    bool mediaWritesPending() const;
    MediaWriteStatus mediaWriteStatus() const;
    // The write queue's live level for the buffer bar. Lock-free for the numbers; never waits for the command
    // path (the controller mutex is held while a stopped take drains). `used`/`capacity` are in the unit the
    // mode names: "frames" = queued frames; "none" = no bar (H.264, ProRes, stills, time-lapse).
    struct FrameBufferStatus {
        uint64_t used = 0;
        uint64_t capacity = 0;
        std::string mode = "none";
        bool recording = false;  // frames are being accepted (false as soon as the take stops, while it drains)
    };
    FrameBufferStatus frameBufferStatus() const;
    // Lock-free: true while the write queue accepts frames (a raw take runs). Safe on libcamera's thread.
    bool rawTakeActive() const;
    // True when CineMate Log is on and the CURRENT configured raw stream can really carry it (same test as
    // the take: buildCdngLogTake). cdng_log_bits keeps meaning what the setting asks for.
    bool cdngLogApplicable() const;
    StillExposureStatus stillExposureStatus() const;
    std::string photoWriteError() const;

    bool capturePhoto(PhotoCaptureFormat format = PhotoCaptureFormat::Dng, unsigned count = 1);
    bool startTimelapse(PhotoCaptureFormat format, double intervalSeconds);
    bool stopTimelapse();
    bool timelapseActive() const;
    double timelapseIntervalSeconds() const;
    uint64_t timelapseShotCount() const;
    bool startRecording(const AudioRecordingOptions &audioOptions = {},
                        const GyroRecordingOptions &gyroOptions = {},
                        const TakeOptions &take = {});
    // stopUs > 0 (design 6.2): waits, without the controller lock, until the frame gate has seen a frame at or after
    // stopUs (or stopUs + max(3 T, 100 ms) has passed), so the clip holds the slots up to stopUs; a stopUs already past
    // stops at once. 0 = stop now, as before.
    bool stopRecording(int64_t stopUs = 0);
    TakeSnapshot takeSnapshot() const;
    // Storage pre-roll: a short raw take at the mode's maximum fps through the real write path, then deleted. Not a take
    // (no REC, no recording event, no audio, no gyro, no safety stop). Core's pre-roll thread calls these two only.
    struct StoragePrerollResult {
        std::string error;       // "" = the writes and the delete went well
        double fps = 0;
        double measuredFps = 0;  // from the sensor timestamps of the first and last enqueued frame; 0 = not measurable
        uint64_t frames = 0;     // frames written
        uint64_t dropped = 0;    // frames the queue dropped (not shown as a warning)
        uint64_t bytes = 0;      // size of the clip before it was deleted
        bool mediumGone = false;
    };
    bool startStoragePreroll(std::string *error, double *fpsOut);
    std::string storagePrerollError() const;   // lock-free: the write error latched so far
    StoragePrerollResult finishStoragePreroll();

    CameraState state() const;
    CaptureSettings settings() const;
    std::string sensorName() const;
    std::vector<SensorMode> sensorModes() const;
    SensorBinning sensorBinning() const;
    bool sensorMono() const;       // the sensor reads out monochrome (IMX585 mono)
    bool isRecording() const;
    std::string lastError() const;
    std::string recordingError() const;
    PhaseLockStatus phaseLockStatus() const;
    bool recordingHasDroppedFrames() const { return recordingDropWarning_.dropped(); }
    uint64_t recordingDroppedFrames() const { return recordingDropWarning_.droppedFrames(); }
    // The take's audio input level, 0-100, as the last audio_level event gave it (0 when no take records sound).
    int audioInputLevel() const { return audioInputLevel_.load(std::memory_order_relaxed); }

private:
    class CameraSession;

    bool applySettingsLocked(CaptureSettings nextSettings, bool requiresReconfigure, bool commit = true);
    bool applyFpsStepLocked(double effectiveFps, bool rampingTake, bool commit, const CaptureSettings *rung = nullptr);
    // T34: what the ladder knows of each rung in base's format, the active test, the rewrite of a
    // request into the rung its FPS picks, the derived state fields, the file.
    std::vector<ladder::RungState> ladderStatesLocked(const ladder::Ladder &ladder, const CaptureSettings &base) const;
    bool ladderActiveForLocked(const CaptureSettings &base) const;
    bool ladderRewriteLocked(CaptureSettings &next) const;
    bool ladderReapplyLocked();
    void fillLadderFieldsLocked(CaptureSettings &out) const;
    void fillResolutionOptionsLocked(CaptureSettings &out) const;
    void fillLimitFieldsLocked(CaptureSettings &out) const;
    // The probe's entry for a mode in Core's identity (the active picture); false in simulation or before the probe.
    uint32_t modeBinningLocked(const ladder::Rung &rung) const;
    sustained::Mode limitModeLocked(const ladder::Rung &rung) const;
    sustained::Context limitContextLocked(const CaptureSettings &settings) const;
    sustained::Context stepContextLocked(const sustained::Context &context, const ladder::Rung &rung, RecordingFormat format) const;
    std::vector<ladder::Rung> poolModesLocked() const;
    std::vector<ladder::Rung> enabledModesLocked(const ladder::Ladder &list) const;
    std::vector<std::pair<ladder::Lever, std::function<void(sustained::Context &)>>> ladderLeversLocked() const;
    std::vector<ladder::Candidate> candidatesLocked(const ladder::Ladder &list, const CaptureSettings &base) const;
    bool probedModeLocked(const ladder::Rung &rung, SensorMode *mode) const;
    void fillClipNameExampleLocked(CaptureSettings &out) const;
    std::string clipNameSensorLocked() const;
    void fillRungExtrasLocked(ladder::RungState &state, const ladder::Rung &rung) const;
    std::string modeLadderJsonLocked(const ladder::Ladder &ladder, const std::vector<std::string> &errors,
                                     const std::vector<std::string> &warnings) const;
    void restoreFpsAfterRampLocked();
    bool commitHdrKnobsLocked(const CaptureSettings &next);
    void persistSettingsLocked();
    void restoreModeGeometryLocked(CaptureSettings &next) const;
    bool validateResolution(Resolution resolution);
    void setErrorLocked(std::string error);
    void emitSettingsEventLocked();
    bool cdngLogApplicableLocked() const;
    void emitLogAppliedIfChangedLocked();   // re-send the settings event when only cdng_log_applied moved
    void emitRecordingEventLocked();
    bool queuePhotoCaptureLocked(PhotoCaptureFormat format, const std::string &basePath,
                                 std::function<void()> onSaved = {}, unsigned count = 1);
    void completeTimelapseShot(uint64_t sequence);
    void emitTimelapseProgressLocked();
    void timelapseLoop();
    void emitTimelapseEvent(bool active, double intervalSeconds, const std::string &folderPath);
    void emitTimelapseFrameEvent(uint64_t frameIndex);

    mutable std::mutex mutex_;
    mutable std::mutex timelapseMutex_;
    std::condition_variable timelapseCv_;
    std::thread timelapseThread_;
    EventCallback eventCallback_;
    PreviewCallback previewCallback_;
    RecordingDropWarning recordingDropWarning_;
    std::function<void()> droppedFrameHook_;
    CameraState state_ = CameraState::Offline;
    CaptureSettings settings_{};
    std::map<RecordingFormat, CaptureSettings> formatSettings_;
    std::optional<CaptureSettings> stillSettings_;
    std::string mediaRoot_;
    std::set<std::string> clipFolderNames_;                 // the media root's names (setClipFolderNames; mutex_)
    std::string lastError_;
    bool simulateCamera_ = false;
    bool recording_ = false;
    std::optional<bool> lastEmittedLogApplied_;             // cdng_log_applied as the last settings event carried it (mutex_)
    std::atomic<bool> prerollTake_{false};                  // a storage pre-roll's take runs (recording_ stays false)
    std::atomic<int> audioInputLevel_{0};                   // the last audio_level of a take, for the WebUI's meter
    std::optional<CaptureSettings> prerollSaved_;
    std::string prerollFolder_;
    double prerollFps_ = 0;
    bool recordingFailureReported_ = false;
    std::string recordingFailureMessage_;
    std::string externalFailureMessage_;
    bool externalMediumGone_ = false;
    std::string recordingFaultName_;
    bool timelapseStopRequested_ = false;
    bool timelapseActive_ = false;
    double timelapseIntervalSeconds_ = 0;
    uint64_t timelapseFrameIndex_ = 1;
    uint64_t timelapseShotCount_ = 0;
    uint64_t timelapseSequence_ = 0;
    PhotoCaptureFormat timelapseFormat_ = PhotoCaptureFormat::Dng;
    std::string timelapseFolderPath_;
    // Speed ramping (T31): the exposure the operator set, kept across clamps while
    // keep-exposure ramps shorten it; the take's start rate, restored at stop.
    uint32_t rampNominalShutterUs_ = 0;
    double rampTakeBaseFps_ = 0.0;
    bool rampTakeChanged_ = false;
    sustained::Context ladderContext_;   // the application's half of the known limits' inputs
    ladder::Ladder modeLadder_;   // T34, parsed from the settings_.modeLadder* text; set only where those are written
    // Hand picks over an active ladder, per fps (key: fps x 1000): the mode and Log the operator chose there. An fps
    // change back to that fps brings the pick back (Patrik, 2026-11-28: "remember per fps, quietly"). Cleared by a
    // ladder edit, a Record format change and Dynamic resolution off; not persisted (mutex_).
    struct LadderPick {
        Resolution resolution;
        uint32_t rawBitDepth = 12;
        bool clearHdr = false;
        CdngLog cdngLog = CdngLog::Off;
    };
    std::map<long, LadderPick> ladderPicks_;
    void rememberLadderPickLocked();
    bool ladderPickForLocked(double fps, CaptureSettings &requested, bool *changed);
    bool ladderOverride_ = false; // an explicit set_clear_hdr over an active ladder; ends on fps/resolution/format/bit depth/ramp/ladder change; not persisted (mutex_)
    TakeInfo takeInfo_;
    std::unique_ptr<CameraSession> session_;
};

} // namespace apertar
