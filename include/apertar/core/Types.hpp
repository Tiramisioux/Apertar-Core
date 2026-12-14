#pragma once

#include <cstddef>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#include "ProresColorProfile.hpp"

namespace apertar {
struct PreviewExposureReference;

enum class CameraState {
    Offline,
    Starting,
    Ready,
    Standby,
    Recording,
    Error,
    Stopping
};

enum class BayerPattern {
    RGGB,
    GRBG,
    GBRG,
    BGGR,
    Monochrome
};

enum class RawBitDepth : unsigned int {
    Bits8 = 8,
    Bits10 = 10,
    Bits12 = 12,
    Bits16 = 16
};

enum class PixelPacking {
    Unpacked,
    Csi2Packed,
    PispCompressed1
};

enum class RecordingFormat {
    Cdng,
    Mlv,
    H264,
    LossyDng,
    Prores
};

enum class CdngCompression {
    Uncompressed,
    LosslessJpeg
};

// CineMate Log: store the sensor data at a lower depth through a log curve. Runs beside every
// cDNG compression; On (Auto) is always one step below the source depth.
enum class CdngLog {
    Off,
    Auto
};

enum class LossyDngRatio {
    R3,
    R5
};

enum class ProresProfile {
    HQ,
    Standard,
    LT,
    Proxy
};

enum class PhotoCaptureFormat {
    Dng,
    Jpeg,
    Png,
    Tiff,
    DngJpeg,
    DngPng,
    DngTiff
};

enum class TimecodeMode {
    FreeRun,
    RecRun
};

enum class AutofocusMode {
    Manual,
    Auto,
    Continuous
};

enum class AutofocusRange {
    Normal,
    Macro,
    Full
};

enum class AutofocusSpeed {
    Normal,
    Fast
};

struct Resolution {
    uint32_t width = 3840;
    uint32_t height = 2160;

    std::string toString() const
    {
        return std::to_string(width) + "x" + std::to_string(height);
    }
};

// One base of the resolution picker (get_state resolution_options): a sensor readout and the sizes it offers.
struct ResolutionChoice {
    std::string label;      // "2.7K"
    Resolution value{};     // what a pick of the base applies: its full picture, or its first size when that one is left out
    std::vector<std::pair<Resolution, std::string>> sizes;   // the sizes and their frame ratios ("16:9"), by ratio
};

// [{"label":"2.7K","value":"2736x1824","sizes":[{"value":"2736x1540","ratio":"16:9"}]}]; labels are ASCII from Core.
inline std::string resolutionOptionsJson(const std::vector<ResolutionChoice> &choices)
{
    std::string out = "[";
    for (size_t i = 0; i < choices.size(); ++i) {
        const ResolutionChoice &choice = choices[i];
        out += std::string(i ? "," : "") + "{\"label\":\"" + choice.label + "\",\"value\":\"" + choice.value.toString() +
               "\",\"sizes\":[";
        for (size_t k = 0; k < choice.sizes.size(); ++k)
            out += std::string(k ? "," : "") + "{\"value\":\"" + choice.sizes[k].first.toString() + "\",\"ratio\":\"" +
                   choice.sizes[k].second + "\"}";
        out += "]}";
    }
    return out + "]";
}

// [12,10]
inline std::string bitDepthListJson(const std::vector<uint32_t> &depths)
{
    std::string out = "[";
    for (size_t i = 0; i < depths.size(); ++i)
        out += std::string(i ? "," : "") + std::to_string(depths[i]);
    return out + "]";
}

struct WhiteBalanceMeasurement {
    uint32_t kelvin = 0;
    float red = 0.0f;
    float blue = 0.0f;

    bool valid() const
    {
        return std::isfinite(red) && std::isfinite(blue) &&
               red > 0.0f && blue > 0.0f && red <= 32.0f && blue <= 32.0f;
    }
};

struct CaptureSettings {
    Resolution resolution{};
    double fps = 24.0;
    // The project's timeline rate (what a take is conformed to in the edit). Stored for the
    // camera as a whole, like the timecode mode; nothing derives from it yet.
    double conformFps = 25.0;
    bool fpsPhaseLock = false; // Closed-loop cadence lock to the Pi clock (FramePhaseLock).
    bool previewTdn = true; // Temporal denoise in the preview ISP of raw takes. Off is much faster; H.264 and ProRes always keep it.
    bool mediaTrimEnabled = true; // Trim the recording drive after big deletes and when it is mounted (APERTAR_MEDIA_TRIM=0 overrides).
    bool stopOnDroppedFrame = false; // End a take at its first dropped frame (a storage pre-roll is never stopped).
    // Speed ramping (T31): FPS may change during a cDNG/MLV take. Frames are then
    // numbered by count and the clip keeps the FPS it started with as its timeline rate. On by default.
    bool fpsSpeedRamp = true;
    // true: an FPS change keeps the exposure time (brightness); false: keeps the
    // shutter angle (motion blur) through Core's existing rescale.
    bool fpsSpeedRampKeepExposure = false;
    // Experimental: after a ramped take also write <clip>_stretched.wav, the WAV conformed to
    // the clip's timeline with its pitch kept (Rubber Band). The real-time WAV is always kept.
    bool fpsSpeedRampStretchAudio = true;
    // After a ramped take: false = the FPS stays at the value the ramp ended on (it becomes the
    // operator's FPS); true = it returns to the rate the take started with.
    bool fpsSpeedRampReturn = false;
    // How a take's folder (and the files in it) is named: tokens in braces, other characters literal
    // (src/util/ClipName.hpp). The default is the name the camera always made, cDNG_26-10-28_C0001.
    // One setting for the camera as a whole, like the timecode mode.
    std::string clipNameTemplate = "{format}_{date}_{clip}";
    std::string clipNameExample;   // Runtime: the next clip's name for clipNameTemplate (filled by the controller), not persisted.
    std::string cameraId;          // Runtime: the libcamera id of the camera this Core opened ("" before and in --simulate), not persisted.
    std::string cameraPort;        // Runtime: its port, cam0 or cam1 (--camera's, in --simulate), not persisted.
    uint32_t iso = 800;
    bool isoAuto = false;
    bool isoAutoAfterClearHdr = false; // Clear HDR stopped auto ISO; SDR turns it back on.
    uint32_t shutterUs = 20833;
    bool shutterAuto = false;
    double exposureCompensation = 0.0;
    bool exposureCompensationAvailable = false; // Runtime libcamera capability.
    std::string exposureMetering = "centre-weighted";
    uint8_t exposureMeteringModes = 0; // Runtime tuning/pipeline capability mask.
    bool photoModeEnabled = false;
    bool longExposureEnabled = false;
    bool bracketingEnabled = false;
    double bracketingEv = 1.0;
    uint32_t timelapseExposureLimitUs = 0; // Runtime constraint derived from the saved UI interval.
    uint32_t whiteBalanceKelvin = 5600;
    bool whiteBalanceAuto = false;
    bool whiteBalanceAutoAfterClearHdr = false; // Clear HDR stopped auto WB; SDR turns it back on.
    bool whiteBalanceAvailable = false; // Runtime capability of the active tuning, not persisted.
    WhiteBalanceMeasurement whiteBalanceMeasured;
    uint32_t isoMeasured = 0; // Runtime: the analogue gain in use x 100, not persisted.
    bool cdngLogApplied = false; // Runtime: Log is on and the configured raw stream can carry it (cdngLogApplicable).
    uint32_t isoMax = 0;      // Runtime: the current mode's ISO ceiling (Clear HDR, lossless), 0 = none.
    double fpsMax = 0.0;      // Runtime: the current mode's FPS ceiling (sensor, lossless); with the mode ladder, the ladder's.
    double fpsTakeMax = 0.0;  // Runtime (T34): the highest FPS a take in the current mode reaches (its rung's ceiling).
    bool ladderActive = false;     // Runtime (T34): the mode ladder picks the sensor mode from the FPS.
    uint32_t ladderRung = 0;       // Runtime (T34): the running rung, 1-based, 0 = the mode is not a rung.
    bool ladderEnabled = false;    // Runtime (T34): the ladder is switched on (it may be idle, e.g. in H.264).
    bool ladderOverride = false;   // Runtime: an explicit Clear HDR choice holds the mode; the ladder waits for the next fps/mode change.
    uint32_t ladderCount = 0;      // Runtime (T34): resolutions in the ladder.
    std::vector<double> ladderTops; // Runtime (T34): each resolution's top FPS, in order (for the FPS pill labels).
    double limitFps = 0.0;         // Runtime: the known limit of the current mode for 30-minute takes at the storage and levers in use, a step; 0 = none known.
    double limitShortFps = 0.0;    // Runtime: what that mode holds for takes up to about 8 minutes; 0 = none known.
    std::string limitBasis;        // Runtime: measured, derived, probable, unconfirmed, or sensor (no measurement).
    std::string limitBy;           // Runtime: the wall that sets it: back end, encoder, drive, sensor or TDN.
    std::string limitWhy;          // Runtime: one sentence for the limit line under the FPS picker.
    bool splitEffective = false;   // Runtime: the next take is split into part folders, at this fps and format and on this storage.
    std::string ladderText;        // Runtime (T34): the running line, e.g. "Resolution 1 · 3840×2160 · ClearHDR16 · ≤25 · Uncompressed".
    std::vector<ResolutionChoice> resolutionOptions;  // Runtime: the resolution picker for the running sensor, format and bit depth; empty = the UIs' own lists.
    bool resolutionOptionsActivated = false;          // Runtime: resolutionOptions holds the activated modes (Activated sensor modes) and the running size.
    std::vector<uint32_t> rawBitDepthOptions;         // Runtime: the sensor bit depths with activated modes; empty = the UIs' own rules.
    RecordingFormat recordingFormat = RecordingFormat::Cdng;
    CdngCompression cdngCompression = CdngCompression::Uncompressed;
    CdngLog cdngLog = CdngLog::Off;
    LossyDngRatio lossyDngRatio = LossyDngRatio::R3;
    ProresProfile proresProfile = ProresProfile::Standard;
    // Dynamic resolution: the operator's Record format while a ladder step records in another one (the four fields
    // above then hold the step's). Empty = the running format is the Record format. Persistence writes the Record
    // format, so a step never changes what the camera starts in or the other format's saved profile.
    struct RecordFormatChoice {
        RecordingFormat format = RecordingFormat::Cdng;
        LossyDngRatio lossyDngRatio = LossyDngRatio::R3;
        ProresProfile proresProfile = ProresProfile::Standard;
    };
    std::optional<RecordFormatChoice> recordChoice;
    ProresColorProfile proresColorProfile = ProresColorProfile::Standard;
    ProresColorProfile cdngPreviewColorProfile = ProresColorProfile::Standard;
    std::shared_ptr<const PreviewExposureReference> previewExposureReference; // Active ISP, not saved settings.
    std::string tuningFile;
    // Dynamic resolution, one for the camera as a whole like the tuning file, as text: the switch, the enabled modes
    // ("WIDTHxHEIGHT:BITS:hdr|sdr" joined by commas, empty = all the full-frame modes of the sensor) and the WebUI's
    // aspect filter. CameraController keeps modeLadder_ parsed from it and is the only one that writes these.
    bool dynresEnabled = true;
    std::string dynresModes;
    std::string dynresAspects;
    std::string dynresOrder = "auto";   // dynres_order: auto = the table's order, manual = the saved order of dynres_modes
    bool dynresTdnOff = true;        // dynres_tdn=off_in_4k (the default: the optimal lever position): Dynamic resolution turns preview temporal denoise off for an unbinned mode (4K, crops)
    bool dynresTdnRestore = false;   // it did, so it turns it back on for a binned mode; the operator's own switch ends this
    uint32_t rawBitDepth = 12;
    bool clearHdr = false;
    // Clear HDR merge knobs (IMX585). Blend 5 and gain adder 1 are Cinemate's measured operating point;
    // the driver's own default of blend 0 gives a flat black-pedestal picture.
    uint32_t hdrThresholdHigh = 4095;
    uint32_t hdrThresholdLow = 0;
    uint32_t hdrBlend = 5;
    uint32_t hdrGainAdder = 1;
    Resolution h264Resolution{0, 0};
    TimecodeMode timecodeMode = TimecodeMode::FreeRun;
    AutofocusMode autofocusMode = AutofocusMode::Continuous;
    AutofocusRange autofocusRange = AutofocusRange::Normal;
    AutofocusSpeed autofocusSpeed = AutofocusSpeed::Normal;
    double autofocusWindowX = 0.25;
    double autofocusWindowY = 0.25;
    double autofocusWindowWidth = 0.5;
    double autofocusWindowHeight = 0.5;
};

inline bool usesStillBracketing(const CaptureSettings &settings)
{
    return settings.photoModeEnabled && settings.bracketingEnabled && !settings.timelapseExposureLimitUs;
}

inline ProresColorProfile activeIspColorProfile(const CaptureSettings &settings)
{
    if (settings.photoModeEnabled) return ProresColorProfile::Standard;
    if (settings.recordingFormat == RecordingFormat::Prores) return settings.proresColorProfile;
    if (settings.recordingFormat == RecordingFormat::Cdng || settings.recordingFormat == RecordingFormat::LossyDng)
        return settings.cdngPreviewColorProfile;
    return ProresColorProfile::Standard;
}

inline uint32_t timelapseExposureLimitUs(double intervalSeconds)
{
    return std::isfinite(intervalSeconds) && intervalSeconds > 0
        ? static_cast<uint32_t>(std::fmin(30'000'000.0, std::round(intervalSeconds * 1'000'000))) : 0;
}

struct AudioRecordingOptions {
    bool enabled = false;
    bool liveMonitoringEnabled = true;
    std::string inputDevice = "default";
    std::string outputDevice;
    uint32_t sampleRate = 0; // Auto prefers native 48 kHz.
    uint16_t channels = 0; // Auto selects up to two native input channels.
    uint16_t firstChannel = 1;
    std::string sampleFormat = "auto";
    uint8_t inputVolume = 60;
    uint8_t outputVolume = 55;
    double fps = 24.0;
    TimecodeMode timecodeMode = TimecodeMode::FreeRun;
    bool fpsRamp = false; // The take may change FPS: the WAV ends at the last frame's own duration.
};

struct GyroRecordingOptions {
    bool enabled = false;
};

struct RawFrameView {
    const uint8_t *data = nullptr;
    size_t size = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    RawBitDepth bitDepth = RawBitDepth::Bits12;
    uint8_t unpackedBytesPerSample = 0;
    uint32_t cropX = 0;
    uint32_t cropY = 0;
    unsigned int sampleBits = 0;
    bool gradationCompanded = false;
    PixelPacking packing = PixelPacking::Csi2Packed;
    BayerPattern bayerPattern = BayerPattern::RGGB;
    int64_t timestampUs = 0;
};

struct PreviewFrameDescriptor {
    int fd = -1;
    int planeCount = 0;
    int planeFds[3] = { -1, -1, -1 };
    uint32_t planeOffsets[3] = { 0, 0, 0 };
    uint32_t planePitches[3] = { 0, 0, 0 };
    uint32_t planeLengths[3] = { 0, 0, 0 };
    uint32_t slotIndex = 0;
    uint64_t frameId = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t captureWidth = 0;
    uint32_t captureHeight = 0;
    size_t size = 0;
    std::string fourcc = "YUV420";
    int64_t timestampUs = 0;
    bool registration = false;
};

inline const char *toString(CameraState state)
{
    switch (state) {
    case CameraState::Offline: return "offline";
    case CameraState::Starting: return "starting";
    case CameraState::Ready: return "ready";
    case CameraState::Standby: return "standby";
    case CameraState::Recording: return "recording";
    case CameraState::Error: return "error";
    case CameraState::Stopping: return "stopping";
    }
    return "unknown";
}

inline const char *toString(RecordingFormat format)
{
    switch (format) {
    case RecordingFormat::Cdng: return "cdng";
    case RecordingFormat::Mlv: return "mlv";
    case RecordingFormat::H264: return "h264";
    case RecordingFormat::LossyDng: return "lossydng";
    case RecordingFormat::Prores: return "prores";
    }
    return "cdng";
}

inline const char *toString(CdngCompression compression)
{
    return compression == CdngCompression::LosslessJpeg ? "lossless_jpeg" : "none";
}

inline const char *toString(CdngLog log)
{
    switch (log) {
    case CdngLog::Off: return "off";
    case CdngLog::Auto: return "auto";
    }
    return "off";
}

// False for an unknown value (out is then left alone). "off" is Off; "auto", "on" and the legacy explicit
// targets "12", "10", "8" (old settings, presets, scripts) all mean Auto.
inline bool cdngLogFromString(const std::string &value, CdngLog &out)
{
    if (value == "off") out = CdngLog::Off;
    else if (value == "auto" || value == "on" || value == "12" || value == "10" || value == "8") out = CdngLog::Auto;
    else return false;
    return true;
}

// The depth the file really stores: 0 = records linear (log off, or an 8-bit source), else one step down:
// 16 -> 12, 12 -> 10, 10 -> 8.
inline unsigned cdngLogStoredBits(CdngLog log, unsigned sourceBits)
{
    if (log == CdngLog::Off)
        return 0;
    return sourceBits == 16 ? 12 : sourceBits == 12 ? 10 : sourceBits == 10 ? 8 : 0;
}

// CineMate Log works in cDNG and Lossy DNG; H.264, ProRes and (for now) MLV cannot carry it.
inline bool cdngLogAvailable(RecordingFormat format)
{
    return format == RecordingFormat::Cdng || format == RecordingFormat::LossyDng;
}

// The stored depth for these settings (0 = linear). The source depth is rawBitDepth (16 in Clear HDR 16-bit).
// Clear HDR 12-bit cDNG is the exception: its samples are already 12-bit CCMP codes, so only the composed
// 16->12 curve exists for it, so On stores 12 there.
inline unsigned cdngLogBits(const CaptureSettings &settings)
{
    if (!cdngLogAvailable(settings.recordingFormat))
        return 0;
    if (settings.clearHdr && settings.rawBitDepth == 12 && settings.recordingFormat == RecordingFormat::Cdng)
        return settings.cdngLog == CdngLog::Auto ? 12 : 0;
    return cdngLogStoredBits(settings.cdngLog, settings.rawBitDepth);
}

inline const char *toWireValue(LossyDngRatio ratio)
{
    return ratio == LossyDngRatio::R5 ? "5to1" : "3to1";
}

inline const char *toString(ProresProfile profile)
{
    switch (profile) {
    case ProresProfile::HQ: return "hq";
    case ProresProfile::Standard: return "422";
    case ProresProfile::LT: return "lt";
    case ProresProfile::Proxy: return "proxy";
    }
    return "422";
}

// The Record format: the operator's, which a ladder step's format does not change (see recordChoice).
inline CaptureSettings::RecordFormatChoice recordChoiceOf(const CaptureSettings &settings)
{
    if (settings.recordChoice)
        return *settings.recordChoice;
    return { settings.recordingFormat, settings.lossyDngRatio, settings.proresProfile };
}

// The settings with the running format put back to the Record format (what is saved, and what a manual pick starts from).
inline CaptureSettings inRecordFormat(CaptureSettings settings)
{
    if (settings.recordChoice) {
        settings.recordingFormat = settings.recordChoice->format;
        settings.lossyDngRatio = settings.recordChoice->lossyDngRatio;
        settings.proresProfile = settings.recordChoice->proresProfile;
        settings.recordChoice.reset();
    }
    return settings;
}

inline const char *toString(PhotoCaptureFormat format)
{
    switch (format) {
    case PhotoCaptureFormat::Dng: return "dng";
    case PhotoCaptureFormat::Jpeg: return "jpeg";
    case PhotoCaptureFormat::Png: return "png";
    case PhotoCaptureFormat::Tiff: return "tiff";
    case PhotoCaptureFormat::DngJpeg: return "dng_jpeg";
    case PhotoCaptureFormat::DngPng: return "dng_png";
    case PhotoCaptureFormat::DngTiff: return "dng_tiff";
    }
    return "dng";
}

inline const char *toString(TimecodeMode mode)
{
    switch (mode) {
    case TimecodeMode::FreeRun: return "free_run";
    case TimecodeMode::RecRun: return "rec_run";
    }
    return "free_run";
}

inline const char *toString(AutofocusMode mode)
{
    switch (mode) {
    case AutofocusMode::Manual: return "manual";
    case AutofocusMode::Auto: return "auto";
    case AutofocusMode::Continuous: return "continuous";
    }
    return "continuous";
}

inline const char *toString(AutofocusRange range)
{
    switch (range) {
    case AutofocusRange::Normal: return "normal";
    case AutofocusRange::Macro: return "macro";
    case AutofocusRange::Full: return "full";
    }
    return "normal";
}

inline const char *toString(AutofocusSpeed speed)
{
    switch (speed) {
    case AutofocusSpeed::Normal: return "normal";
    case AutofocusSpeed::Fast: return "fast";
    }
    return "normal";
}

} // namespace apertar
