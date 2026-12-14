#include "camera/FramePhaseLock.hpp"
#include "camera/FpsCeiling.hpp"
#include <optional>
#include "camera/CameraController.hpp"
#include <apertar/core/RecordingCapabilities.hpp>
#include "camera/CameraPort.hpp"
#include "camera/DefaultTuningSelection.hpp"
#include "camera/ExposureMetering.hpp"
#include "camera/StillBracketing.hpp"
#include "color/StillColorProcessing.hpp"
#include "color/StillSrgbProfile.hpp"
#include "color/ProresIspProfile.hpp"
#include "camera/ScalerCropGeometry.hpp"
#include "camera/Imx283Modes.hpp"
#include "camera/Imx585Modes.hpp"
#include "util/SettingsFile.hpp"
#include "util/AtomicStillFile.hpp"

#include "audio/AudioRecordingSession.hpp"
#include "cdng/CdngEncoder.hpp"
#include "camera/TuningTdnStrip.hpp"
#include "camera/TuningAf.hpp"
#include "cdng/BlackLevel.hpp"
#include "cdng/FramePath.hpp"
#include "cdng/ClearHdrCcmp.hpp"
#include "cdng/LogCurve.hpp"
#include "color/ColorProfileConfig.hpp"
#include "hardware/Mpu6050RecordingSession.hpp"
#include "ipc/ControlProtocol.hpp"
#include "lossydng/LossyDngEncoder.hpp"
#include "mlv/MlvEncoder.hpp"
#include "video/LibavH264EncoderClient.hpp"
#include "video/H264Hardware.hpp"
#include "util/RecordingFailure.hpp"
#include "util/MediaFault.hpp"
#include "util/MediaProfile.hpp"
#include "util/BufferBudget.hpp"
#include "util/StoragePreroll.hpp"
#include "util/ClipName.hpp"
#include "util/TakeSlots.hpp"
#include "prores/ProresRecorder.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <sstream>
#include <shared_mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__linux__)
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if APERTARCORE_HAS_TURBOJPEG
#include <turbojpeg.h>
#elif APERTARCORE_HAS_JPEG
#include <jpeglib.h>
#endif

#if APERTARCORE_HAS_LIBCAMERA
#include <libcamera/camera.h>
#include <libcamera/camera_manager.h>
#include <libcamera/control_ids.h>
#include <libcamera/controls.h>
#include <libcamera/formats.h>
#include <libcamera/framebuffer_allocator.h>
#include <libcamera/geometry.h>
#include <libcamera/property_ids.h>
#include <libcamera/request.h>
#include <libcamera/stream.h>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace apertar {
namespace {

std::string escapeJson(const std::string &value)
{
    std::ostringstream out;
    for (char ch : value) {
        switch (ch) {
        case '\\':
            out << "\\\\";
            break;
        case '"':
            out << "\\\"";
            break;
        case '\b':
            out << "\\b";
            break;
        case '\f':
            out << "\\f";
            break;
        case '\n':
            out << "\\n";
            break;
        case '\r':
            out << "\\r";
            break;
        case '\t':
            out << "\\t";
            break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                out << "\\u"
                    << std::hex << std::setw(4) << std::setfill('0')
                    << static_cast<int>(static_cast<unsigned char>(ch))
                    << std::dec << std::setfill(' ');
            } else {
                out << ch;
            }
            break;
        }
    }
    return out.str();
}

std::string ladderTopsJson(const std::vector<double> &tops)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < tops.size(); ++i)
        out << (i ? "," : "") << tops[i];
    out << ']';
    return out.str();
}

std::string settingsEvent(const CaptureSettings &settings)
{
    std::ostringstream out;
    out << "{\"event\":\"settings\""
        << ",\"recording_capabilities\":" << recordingCapabilitiesJson()
        << ",\"resolution\":\"" << settings.resolution.toString() << "\""
        << ",\"width\":" << settings.resolution.width
        << ",\"height\":" << settings.resolution.height
        << ",\"fps\":" << std::fixed << std::setprecision(3) << settings.fps
        << ",\"conform_fps\":" << settings.conformFps
        << ",\"iso\":" << settings.iso
        << ",\"iso_auto\":" << (settings.isoAuto ? "true" : "false")
        << ",\"iso_actual\":" << settings.isoMeasured
        << ",\"iso_max\":" << settings.isoMax
        << ",\"fps_max\":" << settings.fpsMax
        << ",\"fps_take_max\":" << settings.fpsTakeMax
        << ",\"ladder_active\":" << (settings.ladderActive ? "true" : "false")
        << ",\"ladder_resolution\":" << settings.ladderRung
        << ",\"ladder_enabled\":" << (settings.ladderEnabled ? "true" : "false")
        << ",\"ladder_override\":" << (settings.ladderOverride ? "true" : "false")
        << ",\"ladder_count\":" << settings.ladderCount
        << ",\"ladder_text\":\"" << escapeJson(settings.ladderText) << "\""
        << ",\"ladder_tops\":" << ladderTopsJson(settings.ladderTops)
        << ",\"resolution_options\":" << resolutionOptionsJson(settings.resolutionOptions)
        << ",\"raw_bit_depth_options\":" << bitDepthListJson(settings.rawBitDepthOptions)
        << ",\"limit_fps\":" << settings.limitFps
        << ",\"limit_short_fps\":" << settings.limitShortFps
        << ",\"limit_basis\":\"" << escapeJson(settings.limitBasis) << "\""
        << ",\"limit_by\":\"" << escapeJson(settings.limitBy) << "\""
        << ",\"limit_why\":\"" << escapeJson(settings.limitWhy) << "\""
        << ",\"split_effective\":" << (settings.splitEffective ? "true" : "false")
        << ",\"iso_auto_after_clear_hdr\":" << (settings.isoAutoAfterClearHdr ? "true" : "false")
        << ",\"shutter_us\":" << settings.shutterUs
        << ",\"shutter_auto\":" << (settings.shutterAuto ? "true" : "false")
        << ",\"exposure_compensation\":" << settings.exposureCompensation
        << ",\"exposure_compensation_available\":" << (settings.exposureCompensationAvailable ? "true" : "false")
        << "," << exposureMeteringJson(settings)
        << ",\"photo_mode_enabled\":" << (settings.photoModeEnabled ? "true" : "false")
        << ",\"photo_long_exposure_enabled\":" << (settings.longExposureEnabled ? "true" : "false")
        << ",\"photo_bracketing_enabled\":" << (settings.bracketingEnabled ? "true" : "false")
        << ",\"photo_bracketing_ev\":" << settings.bracketingEv
        << ",\"wb_kelvin\":" << settings.whiteBalanceKelvin
        << ",\"wb_auto\":" << (settings.whiteBalanceAuto ? "true" : "false")
        << ",\"wb_auto_after_clear_hdr\":" << (settings.whiteBalanceAutoAfterClearHdr ? "true" : "false")
        << ",\"wb_available\":" << (settings.whiteBalanceAvailable ? "true" : "false")
        << ",\"wb_measured\":" << (settings.whiteBalanceMeasured.valid() ? "true" : "false")
        << ",\"wb_actual_kelvin\":" << settings.whiteBalanceMeasured.kelvin
        << ",\"wb_actual_red_gain\":" << settings.whiteBalanceMeasured.red
        << ",\"wb_actual_blue_gain\":" << settings.whiteBalanceMeasured.blue
        << ",\"recording_format\":\"" << toString(settings.recordingFormat) << "\""
        << ",\"cdng_compression\":\"" << toString(settings.cdngCompression) << "\""
        << ",\"cdng_log\":\"" << toString(settings.cdngLog) << "\""
        << ",\"cdng_log_bits\":" << cdngLogBits(settings)
        << ",\"cdng_log_available\":" << (cdngLogAvailable(settings.recordingFormat) ? "true" : "false")
        << ",\"cdng_log_applied\":" << (settings.cdngLogApplied ? "true" : "false")
        << ",\"lossy_dng_ratio\":\"" << toWireValue(settings.lossyDngRatio) << "\""
        << ",\"prores_profile\":\"" << toString(settings.proresProfile) << "\""
        << ",\"prores_color_profile\":\"" << toString(settings.proresColorProfile) << "\""
        << ",\"cdng_preview_color_profile\":\"" << toString(settings.cdngPreviewColorProfile) << "\""
        << ",\"preview_exposure_reference\":" << previewExposureReferenceJson(settings.previewExposureReference.get())
        << ",\"tuning_file\":\"" << escapeJson(settings.tuningFile) << "\""
        << ",\"raw_bit_depth\":" << settings.rawBitDepth
        << ",\"clear_hdr\":" << (settings.clearHdr ? "true" : "false")
        << ",\"hdr_threshold_high\":" << settings.hdrThresholdHigh
        << ",\"hdr_threshold_low\":" << settings.hdrThresholdLow
        << ",\"hdr_blend\":" << settings.hdrBlend
        << ",\"hdr_gain_adder\":" << settings.hdrGainAdder
        << ",\"h264_resolution\":\"" << (settings.h264Resolution.width > 0 && settings.h264Resolution.height > 0
                                             ? settings.h264Resolution.toString()
                                             : "match") << "\""
        << ",\"h264_width\":" << settings.h264Resolution.width
        << ",\"h264_height\":" << settings.h264Resolution.height
        << ",\"timecode_mode\":\"" << toString(settings.timecodeMode) << "\""
        << ",\"fps_phase_lock\":" << (settings.fpsPhaseLock ? "true" : "false")
        << ",\"preview_tdn\":" << (settings.previewTdn ? "true" : "false")
        << ",\"stop_on_dropped_frame\":" << (settings.stopOnDroppedFrame ? "true" : "false")
        << ",\"fps_speed_ramp\":" << (settings.fpsSpeedRamp ? "true" : "false")
        << ",\"fps_speed_ramp_keep_exposure\":" << (settings.fpsSpeedRampKeepExposure ? "true" : "false")
        << ",\"fps_speed_ramp_stretch_audio\":" << (settings.fpsSpeedRampStretchAudio ? "true" : "false")
        << ",\"fps_speed_ramp_after\":\"" << (settings.fpsSpeedRampReturn ? "return" : "stay") << "\""
        << ",\"clip_name_template\":\"" << escapeJson(settings.clipNameTemplate) << "\""
        << ",\"clip_name_example\":\"" << escapeJson(settings.clipNameExample) << "\""
        << ",\"camera_id\":\"" << escapeJson(settings.cameraId) << "\""
        << ",\"camera_port\":\"" << escapeJson(settings.cameraPort) << "\""
        << ",\"af_mode\":\"" << toString(settings.autofocusMode) << "\""
        << ",\"af_range\":\"" << toString(settings.autofocusRange) << "\""
        << ",\"af_speed\":\"" << toString(settings.autofocusSpeed) << "\""
        << ",\"af_window_x\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowX
        << ",\"af_window_y\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowY
        << ",\"af_window_w\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowWidth
        << ",\"af_window_h\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowHeight
        << "}";
    return out.str();
}

uint32_t shutterUsForPreservedAngle(uint32_t currentShutterUs, double currentFps, double nextFps)
{
    if (currentShutterUs == 0 || !(currentFps > 0.0) || !(nextFps > 0.0))
        return currentShutterUs;

    const double scaled = static_cast<double>(currentShutterUs) * (currentFps / nextFps);
    const int64_t rounded = std::max<int64_t>(1, std::llround(scaled));
    return std::clamp<uint32_t>(rounded, 1u, 1'000'000u);
}

RecordingFormat recordingFormatFromString(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (char ch : value)
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));

    if (normalized == "mlv")
        return RecordingFormat::Mlv;
    if (normalized == "h264" || normalized == "h.264" || normalized == "mp4")
        return RecordingFormat::H264;
    if (normalized == "prores")
        return RecordingFormat::Prores;
    if (normalized == "lossydng" || normalized == "lossy_dng" ||
        normalized == "cdng3to1" || normalized == "cdng 3to1" || normalized == "cdng 3:1" ||
        normalized == "cinemadng 3to1" || normalized == "cinemadng 3:1" ||
        normalized == "cdng5to1" || normalized == "cdng 5to1" || normalized == "cdng 5:1" ||
        normalized == "cinemadng 5to1" || normalized == "cinemadng 5:1")
        return RecordingFormat::LossyDng;
    return RecordingFormat::Cdng;
}

bool isProcessedVideoFormat(RecordingFormat format)
{
    return format == RecordingFormat::H264 || format == RecordingFormat::Prores;
}

LossyDngRatio lossyDngRatioFromString(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (char ch : value) {
        if (std::isalnum(static_cast<unsigned char>(ch)))
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return normalized == "5to1" || normalized == "51" || normalized == "5" ||
           normalized == "cdng5to1" ? LossyDngRatio::R5 : LossyDngRatio::R3;
}

bool isFixedTenBitRecordingFormat(RecordingFormat format)
{
    return isProcessedVideoFormat(format);
}

uint32_t normalizeRawBitDepth(uint32_t bitDepth)
{
    if (bitDepth == 8)
        return 8u;
    if (bitDepth == 10)
        return 10u;
    if (bitDepth == 16)
        return 16u;     // a legal value; which sensor and mode may use it is decided per sensor
    return 12u;
}

bool isSupportedH264Resolution(const Resolution &resolution)
{
    if (resolution.width == 0 && resolution.height == 0)
        return true;
    if (recordingCapabilities().hardwareH264 && (resolution.width > 1920 || resolution.height > 1080))
        return false;

    struct Size {
        uint32_t width;
        uint32_t height;
    };
    static constexpr Size kSupportedSizes[] = {
        { 1920, 1080 }, { 1920, 1038 }, { 1920, 1012 }, { 1920, 960 }, { 1920, 872 },
        { 1920, 864 }, { 1920, 816 }, { 1920, 804 }, { 1920, 768 }, { 1920, 752 },
        { 2560, 1440 }, { 2560, 1384 }, { 2560, 1348 }, { 2560, 1280 }, { 2560, 1164 },
        { 2560, 1152 }, { 2560, 1088 }, { 2560, 1072 }, { 2560, 1024 }, { 2560, 1004 }
    };

    for (const Size &size : kSupportedSizes) {
        if (resolution.width == size.width && resolution.height == size.height)
            return true;
    }
    return false;
}

bool isSupportedProcessedVideoResolution(RecordingFormat format, const Resolution &resolution)
{
    (void)format;
    return isSupportedH264Resolution(resolution);
}

Resolution normalizeProcessedVideoResolution(RecordingFormat format, const Resolution &resolution)
{
    return isSupportedProcessedVideoResolution(format, resolution)
        ? resolution
        : CaptureSettings{}.h264Resolution;
}

TimecodeMode timecodeModeFromString(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (char ch : value)
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));

    if (normalized == "rec_run" || normalized == "recrun")
        return TimecodeMode::RecRun;
    return TimecodeMode::FreeRun;
}

AutofocusMode autofocusModeFromString(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (char ch : value)
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));

    if (normalized == "manual")
        return AutofocusMode::Manual;
    if (normalized == "auto")
        return AutofocusMode::Auto;
    return AutofocusMode::Continuous;
}

AutofocusRange autofocusRangeFromString(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (char ch : value)
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));

    if (normalized == "macro")
        return AutofocusRange::Macro;
    if (normalized == "full")
        return AutofocusRange::Full;
    return AutofocusRange::Normal;
}

AutofocusSpeed autofocusSpeedFromString(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (char ch : value)
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));

    if (normalized == "fast")
        return AutofocusSpeed::Fast;
    return AutofocusSpeed::Normal;
}

// mode_ladder.conf as text, true only when the whole file was read. A read can fail after the open (an I/O
// error; a directory opens but cannot be read) and leave a short or empty text while the ifstream still reads as
// good (libstdc++ catches the error inside operator<<), so the text's size is compared with file_size, which
// also fails on a directory.
bool readModeLadderFile(const std::filesystem::path &path, std::string &text)
{
    std::ifstream file(path);
    if (!file)
        return false;
    std::stringstream content;
    content << file.rdbuf();
    text = content.str();
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    return !ec && text.size() == size;
}

std::filesystem::path persistedSettingsPath()
{
    const char *xdgConfig = std::getenv("XDG_CONFIG_HOME");
    if (xdgConfig && *xdgConfig)
        return std::filesystem::path(xdgConfig) / "apertar-core" / "camera_settings.conf";

    const char *home = std::getenv("HOME");
    if (home && *home)
        return std::filesystem::path(home) / ".config" / "apertar-core" / "camera_settings.conf";

    return std::filesystem::temp_directory_path() / "apertar-core-camera_settings.conf";
}

// The mode ladder lived in this file beside camera_settings.conf; it is read only to take it over.
std::filesystem::path modeLadderPath()
{
    return persistedSettingsPath().parent_path() / "mode_ladder.conf";
}

bool resolutionMatches(const Resolution &resolution, uint32_t width, uint32_t height)
{
    return resolution.width == width && resolution.height == height;
}

bool isImx585LowResolutionAlias(const Resolution &resolution)
{
    return resolutionMatches(resolution, 1920, 1080) ||
           resolutionMatches(resolution, 1928, 1090);
}

bool isImx585HighResolutionAlias(const Resolution &resolution)
{
    return resolutionMatches(resolution, 3840, 2160) ||
           resolutionMatches(resolution, 3856, 2180) ||
           resolutionMatches(resolution, 3840, 2200);   // the 16-bit Clear HDR readout counts as 4K
}

// The IMX585 mode tables (camera/Imx585Modes.hpp) in Core's terms. The old sizes that clients,
// settings and the other sensors' lists still send (1332x990, 2028x1080, 1928x1090, 4056x2160,
// 3856x2180, 3840x2200 ...) mean the two base modes; everything else is a table row or nothing.
Resolution imx585AliasResolution(const Resolution &resolution)
{
    if (resolutionMatches(resolution, 1332, 990) ||
        resolutionMatches(resolution, 2028, 1080) ||
        resolutionMatches(resolution, 2028, 1520) ||
        isImx585LowResolutionAlias(resolution))
        return Resolution{ 1920, 1080 };
    if (resolutionMatches(resolution, 4056, 2160) ||
        resolutionMatches(resolution, 4056, 3040) ||
        isImx585HighResolutionAlias(resolution))
        return Resolution{ 3840, 2160 };
    return resolution;
}

// A size the IMX585 knows in some class (hidden by the width policy or not), or an old alias of one.
bool isImx585KnownResolution(const Resolution &resolution)
{
    return apertar::imx585::anyClassHas(resolution.width, resolution.height) ||
           isImx585LowResolutionAlias(resolution) || isImx585HighResolutionAlias(resolution);
}

// The IMX585 sizes every sensor's validator accepted before the tables (and still maps to its own nearest
// mode): the Full HD and 3840-wide crops. The other table sizes are IMX585 only.
bool isImx585LegacyCropResolution(const Resolution &resolution)
{
    for (const uint32_t height : { 1038u, 1036u, 1012u, 960u, 872u, 864u, 816u, 804u, 768u, 752u }) {
        if (resolutionMatches(resolution, 1920, height))
            return true;
    }
    for (const uint32_t height : { 2076u, 2072u, 2024u, 1920u, 1744u, 1728u, 1632u, 1608u, 1536u, 1504u }) {
        if (resolutionMatches(resolution, 3840, height))
            return true;
    }
    return false;
}

// Filled once by the startup probe (probeSensorModesOnce); empty if it did not run.
std::mutex probedSensorModesMutex;
std::vector<CameraController::SensorMode> probedSensorModes;
#if APERTARCORE_HAS_LIBCAMERA
bool sensorModesProbed = false;
#endif

// The sizes the probe found in a class (bit depth, Clear HDR), as the driver delivers them.
std::vector<apertar::imx585::Size> probedImx585Sizes(apertar::imx585::Class cls)
{
    std::vector<apertar::imx585::Size> sizes;
    std::lock_guard<std::mutex> lock(probedSensorModesMutex);
    for (const auto &mode : probedSensorModes) {
        if (mode.bitDepth == apertar::imx585::bitDepthOf(cls) && mode.clearHdr == apertar::imx585::clearHdrClass(cls))
            sizes.push_back({ mode.size.width, mode.size.height });
    }
    return sizes;
}

// A 1.85:1 request in the height the installed driver has (2072 or 2076, 1036 or 1038).
Resolution driverCropResolution(apertar::imx585::Class cls, const Resolution &requested)
{
    const auto size = apertar::imx585::driverCropSize(cls, { requested.width, requested.height }, probedImx585Sizes(cls));
    return Resolution{ size.width, size.height };
}

// Ladder rungs saved with the other driver's 1.85:1 height take this driver's.
void followDriverCropSizes(std::vector<ladder::Rung> &rungs)
{
    for (ladder::Rung &rung : rungs) {
        const Resolution followed = driverCropResolution(apertar::imx585::classFor(rung.bits, rung.clearHdr),
                                                         Resolution{ rung.width, rung.height });
        rung.width = followed.width;
        rung.height = followed.height;
    }
}

// The row of a class that an active size stands for: the size itself, else (a size from another class
// or sensor) the nearest row. Never null while the width policy leaves the class a row.
const apertar::imx585::Mode *imx585ModeForResolution(apertar::imx585::Class cls, const Resolution &requested)
{
    const Resolution wanted = driverCropResolution(cls, imx585AliasResolution(requested));
    if (const auto *mode = apertar::imx585::find(cls, wanted.width, wanted.height))
        return mode;
    return apertar::imx585::nearest(cls, wanted.width, wanted.height);
}

bool isImx477Resolution(const Resolution &resolution)
{
    if (resolutionMatches(resolution, 1332, 990) ||
        resolutionMatches(resolution, 2028, 1520) ||
        resolutionMatches(resolution, 2028, 1080) ||
        resolutionMatches(resolution, 4056, 3040) ||
        resolutionMatches(resolution, 4056, 2160))
        return true;

    if (resolution.width == 2028) {
        switch (resolution.height) {
        case 1140:
        case 1096:
        case 1068:
        case 1014:
        case 922:
        case 914:
        case 864:
        case 848:
        case 812:
        case 796:
            return true;
        default:
            break;
        }
    }

    if (resolution.width == 4056) {
        switch (resolution.height) {
        case 2280:
        case 2192:
        case 2136:
        case 2028:
        case 1844:
        case 1828:
        case 1728:
        case 1696:
        case 1624:
        case 1592:
            return true;
        default:
            break;
        }
    }

    return false;
}

Resolution normalizedImx477Resolution(Resolution requested)
{
    if (isImx477Resolution(requested))
        return requested;
    if (isImx585LowResolutionAlias(requested) ||
        resolutionMatches(requested, 1920, 1080) ||
        resolutionMatches(requested, 1928, 1090))
        return Resolution{ 2028, 1080 };
    if (isImx585HighResolutionAlias(requested) ||
        resolutionMatches(requested, 4056, 2160))
        return Resolution{ 4056, 2160 };
    if (resolutionMatches(requested, 4056, 3040))
        return Resolution{ 4056, 3040 };
    return Resolution{ 2028, 1080 };
}

bool isImx294Resolution(const Resolution &resolution)
{
    return resolutionMatches(resolution, 4144, 2176) ||
           resolutionMatches(resolution, 4176, 2176) ||
           resolutionMatches(resolution, 3872, 2176) ||
           resolutionMatches(resolution, 4096, 2048) ||
           resolutionMatches(resolution, 4096, 1844) ||
           resolutionMatches(resolution, 4096, 1744) ||
           resolutionMatches(resolution, 4096, 1716) ||
           resolutionMatches(resolution, 4096, 1640) ||
           resolutionMatches(resolution, 2048, 1080) ||
           resolutionMatches(resolution, 1920, 1080) ||
           resolutionMatches(resolution, 3792, 2824) ||
           resolutionMatches(resolution, 3792, 2528) ||
           resolutionMatches(resolution, 3392, 2824);
}

bool isImx294TenBitResolution(const Resolution &resolution)
{
    return resolutionMatches(resolution, 4144, 2176) ||
           resolutionMatches(resolution, 3872, 2176) ||
           resolutionMatches(resolution, 4096, 2048) ||
           resolutionMatches(resolution, 4096, 1844) ||
           resolutionMatches(resolution, 4096, 1744) ||
           resolutionMatches(resolution, 4096, 1716) ||
           resolutionMatches(resolution, 4096, 1640) ||
           resolutionMatches(resolution, 2048, 1080) ||
           resolutionMatches(resolution, 1920, 1080) ||
           resolutionMatches(resolution, 3792, 2824) ||
           resolutionMatches(resolution, 3792, 2528) ||
           resolutionMatches(resolution, 3392, 2824);
}

bool isImx294TwelveBitResolution(const Resolution &resolution)
{
    return resolutionMatches(resolution, 4176, 2176) ||
           resolutionMatches(resolution, 3872, 2176) ||
           resolutionMatches(resolution, 4096, 2048) ||
           resolutionMatches(resolution, 4096, 1844) ||
           resolutionMatches(resolution, 4096, 1744) ||
           resolutionMatches(resolution, 4096, 1716) ||
           resolutionMatches(resolution, 4096, 1640) ||
           resolutionMatches(resolution, 2048, 1080) ||
           resolutionMatches(resolution, 1920, 1080) ||
           resolutionMatches(resolution, 3792, 2824) ||
           resolutionMatches(resolution, 3792, 2528) ||
           resolutionMatches(resolution, 3392, 2824);
}

Resolution normalizedImx294ResolutionForBitDepth(Resolution requested, uint32_t rawBitDepth)
{
    // Retire the small central RAW windows, including saved selections.
    if (resolutionMatches(requested, 1920, 1080))
        return Resolution{ 3872, 2176 };
    if (resolutionMatches(requested, 2048, 1080) ||
        resolutionMatches(requested, 2028, 1080))
        return Resolution{ normalizeRawBitDepth(rawBitDepth) == 10 ? 4144u : 4176u, 2176 };
    if (normalizeRawBitDepth(rawBitDepth) == 10) {
        if (isImx294TenBitResolution(requested))
            return requested;
        if (resolutionMatches(requested, 4056, 3040))
            return Resolution{ 3792, 2824 };
        return Resolution{ 4144, 2176 };
    }

    if (isImx294TwelveBitResolution(requested))
        return requested;
    if (resolutionMatches(requested, 4056, 3040))
        return Resolution{ 3792, 2824 };
    return Resolution{ 4176, 2176 };
}

// IMX283: Core's resolution is the active picture of one of the 57 driver modes (Imx283Modes.hpp);
// the driver's frame is larger by the optical-black columns (left) and rows (bottom).
bool isImx283Resolution(const Resolution &resolution)
{
    return imx283::isActiveSize(resolution.width, resolution.height);
}

Resolution normalizedImx283ResolutionForBitDepth(Resolution requested, uint32_t rawBitDepth)
{
    const imx283::Size size = imx283::normalise({ requested.width, requested.height }, rawBitDepth);
    return Resolution{ size.width, size.height };
}

// The frame the driver delivers for an active size at a bit depth (the active size normalised first).
Resolution imx283TransportForActiveResolution(Resolution active, uint32_t rawBitDepth)
{
    const uint32_t bits = rawBitDepth == 10 ? 10u : 12u;
    active = normalizedImx283ResolutionForBitDepth(active, bits);
    if (const imx283::Mode *mode = imx283::find(bits, active.width, active.height)) {
        const imx283::Size transport = imx283::transportOf(*mode);
        return Resolution{ transport.width, transport.height };
    }
    return active;
}

// The probe lists transport sizes; Core's ladder and clients speak the active picture.
Resolution imx283ActiveForTransport(Resolution transport, uint32_t bitDepth)
{
    const imx283::Size active = imx283::activeOfTransport(bitDepth, transport.width, transport.height);
    return active.width ? Resolution{ active.width, active.height } : transport;
}

CaptureSettings clampCaptureSettings(CaptureSettings settings)
{
    const auto metering = normalizeExposureMetering(settings.exposureMetering);
    settings.exposureMetering = metering.empty() ? "centre-weighted" : metering;
    settings.exposureCompensation = std::isfinite(settings.exposureCompensation)
        ? std::round(std::clamp(settings.exposureCompensation, -3.0, 3.0) * 3.0) / 3.0 : 0.0;
    settings.bracketingEv = std::isfinite(settings.bracketingEv)
        ? std::round(std::clamp(settings.bracketingEv, 1.0 / 3.0, 3.0) * 3.0) / 3.0 : 1.0;
    settings.conformFps = std::isfinite(settings.conformFps) && settings.conformFps >= 1.0 && settings.conformFps <= 120.0
        ? settings.conformFps : 25.0;
    {
        // A template that no longer parses (hand-edited file) falls back to the original name.
        const auto parsed = apertar::clipname::parse(settings.clipNameTemplate);
        settings.clipNameTemplate = parsed.ok ? parsed.normalized : std::string(apertar::clipname::kDefaultTemplate);
    }
    const bool supportedResolution =
        (settings.resolution.width == 1332 && settings.resolution.height == 990) ||
        (settings.resolution.width == 2028 && settings.resolution.height == 1080) ||
        (settings.resolution.width == 2028 && settings.resolution.height == 1520) ||
        (settings.resolution.width == 4056 && settings.resolution.height == 2160) ||
        (settings.resolution.width == 4056 && settings.resolution.height == 3040) ||
        isImx477Resolution(settings.resolution) ||
        isImx585KnownResolution(settings.resolution) ||
        isImx294Resolution(settings.resolution) ||
        isImx283Resolution(settings.resolution);
    if (!supportedResolution) {
        settings.resolution = CaptureSettings{}.resolution;
    }

    if (!(settings.fps > 0.0 && settings.fps <= 280.0))
        settings.fps = CaptureSettings{}.fps;

    if (settings.iso < 50 || settings.iso > 51200)
        settings.iso = CaptureSettings{}.iso;

    if (settings.shutterUs == 0 || settings.shutterUs > 30'000'000)
        settings.shutterUs = CaptureSettings{}.shutterUs;
    if (!settings.photoModeEnabled) settings.timelapseExposureLimitUs = 0;
    if (settings.timelapseExposureLimitUs)
        settings.shutterUs = std::min(settings.shutterUs, settings.timelapseExposureLimitUs);
    if (!(settings.photoModeEnabled && settings.longExposureEnabled)) {
        const uint32_t maximum = settings.photoModeEnabled
            ? uint32_t(std::ceil(1'000'000 / std::min(24.0, settings.fps)))
            : uint32_t(std::ceil(1'000'000 / settings.fps));
        settings.shutterUs = std::min(settings.shutterUs, maximum);
    }

    if (settings.whiteBalanceKelvin < 1500 || settings.whiteBalanceKelvin > 12000)
        settings.whiteBalanceKelvin = CaptureSettings{}.whiteBalanceKelvin;

    if (settings.recordingFormat != RecordingFormat::Cdng &&
        settings.recordingFormat != RecordingFormat::Mlv &&
        settings.recordingFormat != RecordingFormat::H264 &&
        settings.recordingFormat != RecordingFormat::Prores &&
        settings.recordingFormat != RecordingFormat::LossyDng) {
        settings.recordingFormat = CaptureSettings{}.recordingFormat;
    }

    settings.rawBitDepth = normalizeRawBitDepth(settings.rawBitDepth);
    settings.h264Resolution = supportedRecordingSettings(settings).h264Resolution;
    settings.h264Resolution = normalizeProcessedVideoResolution(settings.recordingFormat, settings.h264Resolution);

    settings.autofocusWindowX = std::clamp(settings.autofocusWindowX, 0.0, 1.0);
    settings.autofocusWindowY = std::clamp(settings.autofocusWindowY, 0.0, 1.0);
    settings.autofocusWindowWidth = std::clamp(settings.autofocusWindowWidth, 0.01, 1.0);
    settings.autofocusWindowHeight = std::clamp(settings.autofocusWindowHeight, 0.01, 1.0);
    if (settings.autofocusWindowX + settings.autofocusWindowWidth > 1.0)
        settings.autofocusWindowWidth = std::max(0.01, 1.0 - settings.autofocusWindowX);
    if (settings.autofocusWindowY + settings.autofocusWindowHeight > 1.0)
        settings.autofocusWindowHeight = std::max(0.01, 1.0 - settings.autofocusWindowY);

    return settings;
}

std::string normalizeTuningFilePath(std::string value);

RecordingFormat settingsProfileFormat(RecordingFormat format)
{
    return format == RecordingFormat::LossyDng ? RecordingFormat::Cdng : format;
}

struct PersistedCaptureSettings {
    CaptureSettings active;
    std::map<RecordingFormat, CaptureSettings> formats;
    std::optional<CaptureSettings> still;
};

// A mode_ladder.conf from before the ladder moved here is taken over while none of its keys is saved yet: its
// enabled line is the Dynamic resolution switch, its resolutions the enabled list (thresholds, compression and Log are dropped).
// The file is never written or deleted; a file that cannot be read whole is tried again at the next start.
void takeOverModeLadderFile(CaptureSettings &current, std::map<RecordingFormat, CaptureSettings> &formats,
                            std::optional<CaptureSettings> &still)
{
    std::string text;
    if (!readModeLadderFile(modeLadderPath(), text))
        return;
    const ladder::Ladder old = ladder::parseFile(text);
    const auto takeOver = [&old](CaptureSettings &settings) {
        settings.dynresEnabled = old.enabled;
        settings.dynresModes = ladder::modesText(old.rungs);
        settings.dynresAspects = ladder::aspectsText(old.aspects);
    };
    takeOver(current);
    for (auto &entry : formats)
        takeOver(entry.second);
    if (still)
        takeOver(*still);
}

CaptureSettings loadPersistedCaptureSettings(std::map<RecordingFormat, CaptureSettings> &formats,
                                           std::optional<CaptureSettings> &still)
{
    CaptureSettings current = CaptureSettings{};
    const std::filesystem::path path = persistedSettingsPath();
    std::ifstream input(path);
    if (!input.is_open()) {
        takeOverModeLadderFile(current, formats, still);
        return current;
    }

    bool legacyWhiteBalanceLock = false;
    bool modeLadderKeys = false;
    std::string line;
    while (std::getline(input, line)) {
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        CaptureSettings *target = &current;
        if (key.starts_with("profile.")) {
            const auto separator = key.find('.', 8);
            if (separator == std::string::npos)
                continue;
            const std::string name = key.substr(8, separator - 8);
            if (name != "still" && name != "cdng" && name != "mlv" && name != "h264" && name != "prores")
                continue;
            if (name == "still") {
                if (!still) still = current;
                target = &*still;
            } else {
                target = &formats.try_emplace(recordingFormatFromString(name), current).first->second;
            }
            key = key.substr(separator + 1);
        }
        CaptureSettings &settings = *target;
        if (key.starts_with("dynres_") || key.starts_with("mode_ladder_"))
            modeLadderKeys = true;
        try {
            if (key == "resolution_width")
                settings.resolution.width = static_cast<uint32_t>(std::stoul(value));
            else if (key == "resolution_height")
                settings.resolution.height = static_cast<uint32_t>(std::stoul(value));
            else if (key == "fps")
                settings.fps = std::stod(value);
            else if (key == "conform_fps")
                settings.conformFps = std::stod(value);
            else if (key == "iso")
                settings.iso = static_cast<uint32_t>(std::stoul(value));
            else if (key == "iso_auto")
                settings.isoAuto = std::stoul(value) != 0;
            else if (key == "iso_auto_after_clear_hdr")
                settings.isoAutoAfterClearHdr = std::stoul(value) != 0;
            else if (key == "shutter_us")
                settings.shutterUs = static_cast<uint32_t>(std::stoul(value));
            else if (key == "shutter_auto")
                settings.shutterAuto = std::stoul(value) != 0;
            else if (key == "exposure_compensation")
                settings.exposureCompensation = std::stod(value);
            else if (key == "exposure_metering")
                settings.exposureMetering = value;
            else if (key == "photo_mode_enabled")
                settings.photoModeEnabled = std::stoul(value) != 0;
            else if (key == "long_exposure_enabled")
                settings.longExposureEnabled = std::stoul(value) != 0;
            else if (key == "bracketing_enabled")
                settings.bracketingEnabled = std::stoul(value) != 0;
            else if (key == "bracketing_ev")
                settings.bracketingEv = std::stod(value);
            else if (key == "wb_kelvin")
                settings.whiteBalanceKelvin = static_cast<uint32_t>(std::stoul(value));
            else if (key == "wb_auto")
                settings.whiteBalanceAuto = std::stoul(value) != 0;
            else if (key == "wb_auto_after_clear_hdr")
                settings.whiteBalanceAutoAfterClearHdr = std::stoul(value) != 0;
            else if (key == "wb_locked")
                legacyWhiteBalanceLock = std::stoul(value) != 0;
            else if (key == "recording_format")
                settings.recordingFormat = recordingFormatFromString(value);
            else if (key == "cdng_compression")
                settings.cdngCompression = value == "lossless_jpeg"
                    ? CdngCompression::LosslessJpeg : CdngCompression::Uncompressed;
            else if (key == "cdng_log")
                cdngLogFromString(value, settings.cdngLog);
            else if (key == "lossy_dng_ratio")
                settings.lossyDngRatio = lossyDngRatioFromString(value);
            else if (key == "prores_color_profile")
                parseProresColorProfile(value, settings.proresColorProfile);
            else if (key == "cdng_preview_color_profile")
                parsePreviewColorProfile(value, settings.cdngPreviewColorProfile);
            else if (key == "prores_profile")
                settings.proresProfile = value == "hq" ? ProresProfile::HQ : value == "lt" ? ProresProfile::LT
                    : value == "proxy" ? ProresProfile::Proxy : ProresProfile::Standard;
            else if (key == "tuning_file")
                settings.tuningFile = normalizeTuningFilePath(value);
            else if (key == "dynres_enabled" || key == "mode_ladder_enabled")   // mode_ladder_*: the retired names
                settings.dynresEnabled = (value == "true" || value == "1");
            else if (key == "dynres_modes" || key == "mode_ladder_resolutions")
                settings.dynresModes = value;
            else if (key == "dynres_aspects" || key == "mode_ladder_aspects")
                settings.dynresAspects = value;
            else if (key == "dynres_order")
                settings.dynresOrder = value == "manual" ? "manual" : "auto";
            else if (key == "dynres_tdn")
                settings.dynresTdnOff = value == "off_in_4k";
            else if (key == "dynres_tdn_restore")
                settings.dynresTdnRestore = (value == "true" || value == "1");
            else if (key == "raw_bit_depth")
                settings.rawBitDepth = normalizeRawBitDepth(static_cast<uint32_t>(std::stoul(value)));
            else if (key == "clear_hdr")
                settings.clearHdr = (value == "true" || value == "1");
            else if (key == "hdr_threshold_high")
                settings.hdrThresholdHigh = std::min<uint32_t>(4095u, static_cast<uint32_t>(std::stoul(value)));
            else if (key == "hdr_threshold_low")
                settings.hdrThresholdLow = std::min<uint32_t>(4095u, static_cast<uint32_t>(std::stoul(value)));
            else if (key == "hdr_blend")
                settings.hdrBlend = std::min<uint32_t>(7u, static_cast<uint32_t>(std::stoul(value)));
            else if (key == "hdr_gain_adder")
                settings.hdrGainAdder = std::min<uint32_t>(5u, static_cast<uint32_t>(std::stoul(value)));
            else if (key == "h264_width")
                settings.h264Resolution.width = static_cast<uint32_t>(std::stoul(value));
            else if (key == "h264_height")
                settings.h264Resolution.height = static_cast<uint32_t>(std::stoul(value));
            else if (key == "timecode_mode")
                settings.timecodeMode = timecodeModeFromString(value);
            else if (key == "fps_phase_lock")
                settings.fpsPhaseLock = (value == "true" || value == "1");
            else if (key == "preview_tdn")
                settings.previewTdn = (value == "true" || value == "1");
            else if (key == "media_trim")
                settings.mediaTrimEnabled = !(value == "false" || value == "0");
            else if (key == "stop_on_dropped_frame")
                settings.stopOnDroppedFrame = (value == "true" || value == "1");
            else if (key == "fps_speed_ramp")
                settings.fpsSpeedRamp = (value == "true" || value == "1");
            else if (key == "fps_speed_ramp_keep_exposure")
                settings.fpsSpeedRampKeepExposure = (value == "true" || value == "1");
            else if (key == "fps_speed_ramp_stretch_audio")
                settings.fpsSpeedRampStretchAudio = (value == "true" || value == "1");
            else if (key == "fps_speed_ramp_after")
                settings.fpsSpeedRampReturn = (value == "return");
            else if (key == "clip_name_template")
                settings.clipNameTemplate = value;
            else if (key == "af_mode")
                settings.autofocusMode = autofocusModeFromString(value);
            else if (key == "af_range")
                settings.autofocusRange = autofocusRangeFromString(value);
            else if (key == "af_speed")
                settings.autofocusSpeed = autofocusSpeedFromString(value);
            else if (key == "af_window_x")
                settings.autofocusWindowX = std::stod(value);
            else if (key == "af_window_y")
                settings.autofocusWindowY = std::stod(value);
            else if (key == "af_window_w")
                settings.autofocusWindowWidth = std::stod(value);
            else if (key == "af_window_h")
                settings.autofocusWindowHeight = std::stod(value);
        } catch (...) {
            // Ignore malformed values and keep defaults for resilience.
        }
    }

    // Retired locked gains must not survive as an invisible manual mode.
    if (legacyWhiteBalanceLock)
        current.whiteBalanceAuto = true;
    if (!modeLadderKeys)
        takeOverModeLadderFile(current, formats, still);
    for (auto &[format, profile] : formats) {
        profile.photoModeEnabled = false;
        profile = clampCaptureSettings(profile);
        if (settingsProfileFormat(profile.recordingFormat) != format)
            profile.recordingFormat = format;
    }
    if (still) {
        still->photoModeEnabled = true;
        *still = clampCaptureSettings(*still);
    }
    return clampCaptureSettings(current);
}

void writeCaptureSettings(std::ostream &output, const CaptureSettings &settings, const std::string &prefix)
{
    const CaptureSettings s = clampCaptureSettings(settings);
    output << prefix << "resolution_width=" << s.resolution.width << '\n';
    output << prefix << "resolution_height=" << s.resolution.height << '\n';
    output << prefix << "fps=" << std::fixed << std::setprecision(6) << s.fps << '\n';
    output << prefix << "conform_fps=" << std::fixed << std::setprecision(6) << s.conformFps << '\n';
    output << prefix << "iso=" << s.iso << '\n';
    output << prefix << "iso_auto=" << s.isoAuto << '\n';
    output << prefix << "iso_auto_after_clear_hdr=" << s.isoAutoAfterClearHdr << '\n';
    output << prefix << "shutter_us=" << s.shutterUs << '\n';
    output << prefix << "shutter_auto=" << s.shutterAuto << '\n';
    output << prefix << "exposure_compensation=" << s.exposureCompensation << '\n';
    output << prefix << "exposure_metering=" << s.exposureMetering << '\n';
    output << prefix << "photo_mode_enabled=" << s.photoModeEnabled << '\n';
    output << prefix << "long_exposure_enabled=" << s.longExposureEnabled << '\n';
    output << prefix << "bracketing_enabled=" << s.bracketingEnabled << '\n';
    output << prefix << "bracketing_ev=" << s.bracketingEv << '\n';
    output << prefix << "wb_kelvin=" << s.whiteBalanceKelvin << '\n';
    output << prefix << "wb_auto=" << s.whiteBalanceAuto << '\n';
    output << prefix << "wb_auto_after_clear_hdr=" << s.whiteBalanceAutoAfterClearHdr << '\n';
    output << prefix << "recording_format=" << toString(s.recordingFormat) << '\n';
    output << prefix << "cdng_compression=" << toString(s.cdngCompression) << '\n';
    output << prefix << "cdng_log=" << toString(s.cdngLog) << '\n';
    output << prefix << "lossy_dng_ratio=" << toWireValue(s.lossyDngRatio) << '\n';
    output << prefix << "prores_profile=" << toString(s.proresProfile) << '\n';
    output << prefix << "prores_color_profile=" << toString(s.proresColorProfile) << '\n';
    output << prefix << "clear_hdr=" << s.clearHdr << '\n';
    output << prefix << "hdr_threshold_high=" << s.hdrThresholdHigh << '\n';
    output << prefix << "hdr_threshold_low=" << s.hdrThresholdLow << '\n';
    output << prefix << "hdr_blend=" << s.hdrBlend << '\n';
    output << prefix << "hdr_gain_adder=" << s.hdrGainAdder << '\n';
    output << prefix << "cdng_preview_color_profile=" << toString(s.cdngPreviewColorProfile) << '\n';
    output << prefix << "raw_bit_depth=" << s.rawBitDepth << '\n';
    output << prefix << "h264_width=" << s.h264Resolution.width << '\n';
    output << prefix << "h264_height=" << s.h264Resolution.height << '\n';
    output << prefix << "tuning_file=" << s.tuningFile << '\n';
    output << prefix << "dynres_enabled=" << s.dynresEnabled << '\n';
    output << prefix << "dynres_modes=" << s.dynresModes << '\n';
    output << prefix << "dynres_aspects=" << s.dynresAspects << '\n';
    output << prefix << "dynres_order=" << (s.dynresOrder == "manual" ? "manual" : "auto") << '\n';
    output << prefix << "dynres_tdn=" << (s.dynresTdnOff ? "off_in_4k" : "keep") << '\n';
    output << prefix << "dynres_tdn_restore=" << s.dynresTdnRestore << '\n';
    output << prefix << "timecode_mode=" << toString(s.timecodeMode) << '\n';
    output << prefix << "fps_phase_lock=" << s.fpsPhaseLock << '\n';
    output << prefix << "preview_tdn=" << s.previewTdn << '\n';
    output << prefix << "media_trim=" << s.mediaTrimEnabled << '\n';
    output << prefix << "stop_on_dropped_frame=" << s.stopOnDroppedFrame << '\n';
    output << prefix << "fps_speed_ramp=" << s.fpsSpeedRamp << '\n';
    output << prefix << "fps_speed_ramp_keep_exposure=" << s.fpsSpeedRampKeepExposure << '\n';
    output << prefix << "fps_speed_ramp_stretch_audio=" << s.fpsSpeedRampStretchAudio << '\n';
    output << prefix << "fps_speed_ramp_after=" << (s.fpsSpeedRampReturn ? "return" : "stay") << '\n';
    output << prefix << "clip_name_template=" << s.clipNameTemplate << '\n';
    output << prefix << "af_mode=" << toString(s.autofocusMode) << '\n';
    output << prefix << "af_range=" << toString(s.autofocusRange) << '\n';
    output << prefix << "af_speed=" << toString(s.autofocusSpeed) << '\n';
    output << prefix << "af_window_x=" << std::setprecision(9) << s.autofocusWindowX << '\n';
    output << prefix << "af_window_y=" << s.autofocusWindowY << '\n';
    output << prefix << "af_window_w=" << s.autofocusWindowWidth << '\n';
    output << prefix << "af_window_h=" << s.autofocusWindowHeight << '\n';
}

void persistCaptureSettingsNow(const PersistedCaptureSettings &snapshot)
{
    const std::filesystem::path path = persistedSettingsPath();
    std::ostringstream output;
    writeCaptureSettings(output, snapshot.active, "");
    for (const auto &[format, profile] : snapshot.formats)
        writeCaptureSettings(output, profile, "profile." + std::string(toString(format)) + ".");
    if (snapshot.still)
        writeCaptureSettings(output, *snapshot.still, "profile.still.");
    if (!settingsFile::atomicWrite(path, output.str()))
        std::cerr << "ApertarCore could not persist camera settings: " << path << '\n';
}

class CaptureSettingsPersister {
public:
    ~CaptureSettingsPersister()
    {
        stop();
    }

    void schedule(const CaptureSettings &settings, const std::map<RecordingFormat, CaptureSettings> &formats,
                  const std::optional<CaptureSettings> &still)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latestSettings_ = {clampCaptureSettings(settings), formats, still};
            dirty_ = true;
            if (!worker_.joinable())
                worker_ = std::thread(&CaptureSettingsPersister::run, this);
        }
        cv_.notify_one();
    }

    void flush()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!worker_.joinable()) {
            if (dirty_) {
                const PersistedCaptureSettings latest = latestSettings_;
                dirty_ = false;
                lock.unlock();
                persistCaptureSettingsNow(latest);
            }
            return;
        }

        flushRequested_ = true;
        cv_.notify_one();
        flushedCv_.wait(lock, [this]() { return !dirty_ && !writing_; });
        flushRequested_ = false;
    }

private:
    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopRequested_ = true;
        }
        cv_.notify_one();
        if (worker_.joinable())
            worker_.join();
    }

    void run()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (true) {
            cv_.wait(lock, [this]() { return stopRequested_ || dirty_; });
            if (stopRequested_ && !dirty_)
                break;

            if (!flushRequested_) {
                cv_.wait_for(lock, std::chrono::milliseconds(25), [this]() {
                    return stopRequested_ || flushRequested_;
                });
            }

            const PersistedCaptureSettings latest = latestSettings_;
            dirty_ = false;
            writing_ = true;

            lock.unlock();
            persistCaptureSettingsNow(latest);
            lock.lock();

            writing_ = false;
            flushedCv_.notify_all();

            if (stopRequested_ && !dirty_)
                break;
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable flushedCv_;
    std::thread worker_;
    PersistedCaptureSettings latestSettings_{};
    bool dirty_ = false;
    bool writing_ = false;
    bool flushRequested_ = false;
    bool stopRequested_ = false;
};

CaptureSettingsPersister &captureSettingsPersister()
{
    static CaptureSettingsPersister persister;
    return persister;
}

std::filesystem::path mediaRootPath(const std::string &mediaRoot)
{
    return mediaRoot.empty() ? std::filesystem::path("/media/RAW")
                             : std::filesystem::path(mediaRoot);
}

// ---- Camera by port (src/camera/CameraPort.hpp, design 3.2) ----
// --camera, resolved once, and what the session opened. cam0 / "" is the primary; any other value a secondary.
struct CameraSelectionState {
    std::mutex mutex;
    std::string value;                 // --camera as given
    cameraport::Node node;             // the I2C node of `value` (the primary: cam0's); valid only when it resolved
    bool resolved = false;
    bool cam0Waited = false;           // the primary's wait for cam0's subdev has run
    std::string openedId;              // libcamera id of the camera the session picked
    std::string openedPort;            // its port, "" when neither cam0 nor cam1
    bool noPersist = false;            // the primary fell back to another port's camera: no camera settings are saved
};

CameraSelectionState &cameraSelection()
{
    static CameraSelectionState state;
    return state;
}

bool cameraIsSecondary(const std::string &value)
{
    return cameraport::isSecondary(value);
}

void resolveCameraSelectionLocked(CameraSelectionState &state)
{
    if (state.resolved)
        return;
    state.node = cameraport::resolve({}, cameraIsSecondary(state.value) ? state.value : "cam0");
    state.resolved = true;
}

// The port in the state and in clip names: the opened camera's, else the one --camera names, else cam0.
std::string cameraPortLabel()
{
    auto &state = cameraSelection();
    std::lock_guard<std::mutex> lock(state.mutex);
    resolveCameraSelectionLocked(state);
    if (!state.openedPort.empty())
        return state.openedPort;
    if (state.value == "cam0" || state.value == "cam1")
        return state.value;
    if (!state.node.port.empty())
        return state.node.port;
    return cameraIsSecondary(state.value) ? std::string() : std::string("cam0");
}

// The camera_id / camera_port fields of a settings copy (not persisted).
void fillCameraIdentity(CaptureSettings &settings)
{
    {
        auto &state = cameraSelection();
        std::lock_guard<std::mutex> lock(state.mutex);
        settings.cameraId = state.openedId;
    }
    settings.cameraPort = cameraPortLabel();
}

// ---- Clip names (src/util/ClipName.hpp) ----------------------------------------------------------------
// The {format} token: the prefix the camera always used, without its trailing underscore.
std::string clipNameFormatToken(const CaptureSettings &settings)
{
    switch (settings.recordingFormat) {
    case RecordingFormat::Mlv: return "MLV";
    case RecordingFormat::H264: return "H264";
    case RecordingFormat::LossyDng: return settings.lossyDngRatio == LossyDngRatio::R5 ? "cDNG_5to1" : "cDNG_3to1";
    case RecordingFormat::Prores: return "ProRes";
    case RecordingFormat::Cdng: break;
    }
    return "cDNG";
}

// {res}: 8K, 4K, 2K, 1080p, otherwise "<height>p".
std::string clipNameResolutionLabel(const Resolution &resolution)
{
    if (resolution.width >= 7000) return "8K";
    if (resolution.width >= 3500) return "4K";
    if (resolution.width >= 1900 && resolution.width < 2000 && resolution.height <= 1100) return "1080p";
    if (resolution.width >= 2000 && resolution.width < 3500) return "2K";
    return resolution.height > 0 ? std::to_string(resolution.height) + "p" : std::string();
}

// The values a take's name is made from. `now` is the take start; {tc} uses the wall clock plus the frame
// index within that second at the current fps (the FreeRun timecode formula of the DNG TimeCode tag).
apertar::clipname::Values clipNameValues(const CaptureSettings &settings, const std::string &sensor,
                                         const std::chrono::system_clock::time_point &now)
{
    using namespace apertar::clipname;
    Values v;
    const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    const std::time_t seconds = static_cast<std::time_t>(micros / 1000000);
    std::tm localTime{};
#if defined(_WIN32)
    localtime_s(&localTime, &seconds);
#else
    localtime_r(&seconds, &localTime);
#endif
    v.year = localTime.tm_year % 100;
    v.month = localTime.tm_mon + 1;
    v.day = localTime.tm_mday;
    v.hour = localTime.tm_hour;
    v.minute = localTime.tm_min;
    v.second = localTime.tm_sec;
    const double fps = settings.fps > 0.0 ? settings.fps : 24.0;
    const int nominalFps = std::max(1, static_cast<int>(std::llround(fps)));
    v.frame = std::min(nominalFps - 1, static_cast<int>(static_cast<double>(micros % 1000000) * fps / 1000000.0));
    v.format = clipNameFormatToken(settings);
    v.cam = cameraPortLabel();
    if (v.cam.empty()) v.cam = "cam0";
    v.sensor = sanitize(sensor, 12);
    std::string model = CdngEncoder::Metadata{}.model;   // "Apertar D1", the Model tag of the DNGs
    if (model.rfind("Apertar ", 0) == 0) model.erase(0, 8);
    v.model = sanitize(model, 16);
    if (v.model.empty()) v.model = "Apertar";
    const bool processed = settings.recordingFormat == RecordingFormat::H264 ||
                           settings.recordingFormat == RecordingFormat::Prores;
    v.res = clipNameResolutionLabel(processed && settings.h264Resolution.width > 0 ? settings.h264Resolution
                                                                                  : settings.resolution);
    {
        const double rounded = std::round(fps);
        std::ostringstream f;
        if (std::fabs(fps - rounded) < 0.001) f << static_cast<long>(rounded);
        else f << std::fixed << std::setprecision(3) << fps;
        std::string text = f.str();
        if (text.find('.') != std::string::npos) {
            while (!text.empty() && text.back() == '0') text.pop_back();
            if (!text.empty() && text.back() == '.') text.pop_back();
        }
        v.fps = text + "fps";
    }
    if (settings.recordingFormat != RecordingFormat::H264)
        v.bits = std::to_string(isFixedTenBitRecordingFormat(settings.recordingFormat) ? 10u : settings.rawBitDepth) + "bit";
    if (settings.recordingFormat == RecordingFormat::Cdng)
        v.comp = settings.cdngCompression == CdngCompression::LosslessJpeg ? "lossless" : "none";
    else if (settings.recordingFormat == RecordingFormat::LossyDng)
        v.comp = settings.lossyDngRatio == LossyDngRatio::R5 ? "lossy5" : "lossy3";
    if (settings.cdngLog != CdngLog::Off && cdngLogAvailable(settings.recordingFormat))
        v.log = "Log";
    return v;
}

// The folder name for the next take of these settings; `exists` says whether a name is taken, `existingNames` lists the
// names there for a template with a time token. Nothing is created.
std::string nextClipFolderName(const std::function<bool(const std::string &)> &exists, const std::vector<std::string> &existingNames,
                               const CaptureSettings &settings, const std::string &sensor,
                               const std::chrono::system_clock::time_point &now)
{
    using namespace apertar::clipname;
    Parsed parsed = parse(settings.clipNameTemplate);
    if (!parsed.ok)
        parsed = parse(kDefaultTemplate);
    const Values values = clipNameValues(settings, sensor, now);
    const int clip = nextClipNumber(parsed, values, exists, existingNames);
    if (clip == 0)
        throw std::runtime_error("Could not allocate a unique clip folder.");
    return expand(parsed, values, clip);
}

// The same, probing the folders under `root` on the medium.
std::string nextClipFolderName(const std::filesystem::path &root, const CaptureSettings &settings,
                               const std::string &sensor, const std::chrono::system_clock::time_point &now)
{
    // A time token makes a new name at every take: the numbering then looks at the folders already there.
    std::vector<std::string> existingNames;
    if (apertar::clipname::hasTimeToken(apertar::clipname::parse(settings.clipNameTemplate))) {
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(root, ec))
            existingNames.push_back(entry.path().filename().string());
    }
    return nextClipFolderName([&](const std::string &name) {
        std::error_code ec;
        return std::filesystem::exists(root / name, ec);
    }, existingNames, settings, sensor, now);
}

std::filesystem::path withPhotoExtension(std::filesystem::path basePath, const char *extension)
{
    basePath += extension;
    return basePath;
}

bool photoBasePathExists(const std::filesystem::path &candidateBase)
{
    static const char *kExtensions[] = {
        ".dng",
        ".jpg",
        ".png",
        ".tif",
        ".tiff",
    };

    for (const char *suffix : {"", "_EVm1", "_EV0", "_EVp1", "_BRm", "_BR0", "_BRp"}) {
        for (const char *extension : kExtensions) {
            std::error_code ec;
            if (std::filesystem::exists(withPhotoExtension(candidateBase.string() + suffix, extension), ec))
                return true;
        }
    }

    return false;
}

std::filesystem::path allocatePhotoBasePath(const std::string &mediaRoot)
{
    const std::filesystem::path directory = mediaRootPath(mediaRoot) / "Photos";
    std::error_code dirEc;
    const bool created = std::filesystem::create_directories(directory, dirEc);
    if (dirEc)
        throw std::runtime_error("Could not create Photos folder: " + dirEc.message());
    if (created) syncStillDirectory(directory.parent_path());

    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm localTime{};
#if defined(_WIN32)
    localtime_s(&localTime, &seconds);
#else
    localtime_r(&seconds, &localTime);
#endif

    std::ostringstream prefix;
    prefix << "Still_" << std::put_time(&localTime, "%y-%m-%d");

    static std::mutex allocationMutex;
    static std::unordered_map<std::string, int> nextPhotoByPrefix;

    std::lock_guard<std::mutex> lock(allocationMutex);
    const std::string allocationKey = directory.string() + "|" + prefix.str();
    int &nextPhoto = nextPhotoByPrefix[allocationKey];
    if (nextPhoto < 1)
        nextPhoto = 1;

    for (int photo = nextPhoto; photo <= 9999; ++photo) {
        std::ostringstream name;
        name << prefix.str() << "_C" << std::setw(4) << std::setfill('0') << photo;

        const std::filesystem::path candidateBase = directory / name.str();
        if (!photoBasePathExists(candidateBase)) {
            nextPhoto = photo + 1;
            return candidateBase;
        }
    }

    throw std::runtime_error("Could not allocate a unique photo filename.");
}

std::filesystem::path allocateTimelapseFolder(const std::string &mediaRoot)
{
    const std::filesystem::path root = mediaRootPath(mediaRoot);
    std::error_code rootEc;
    std::filesystem::create_directories(root, rootEc);
    if (rootEc)
        throw std::runtime_error("Could not create media folder: " + rootEc.message());

    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    std::tm localTime{};
#if defined(_WIN32)
    localtime_s(&localTime, &seconds);
#else
    localtime_r(&seconds, &localTime);
#endif

    std::ostringstream prefix;
    prefix << "Timelapse_" << std::put_time(&localTime, "%y-%m-%d");

    for (int sequence = 1; sequence <= 9999; ++sequence) {
        std::ostringstream name;
        name << prefix.str() << "_C" << std::setw(4) << std::setfill('0') << sequence;
        const std::filesystem::path candidate = root / name.str();
        std::error_code existsEc;
        if (!std::filesystem::exists(candidate, existsEc)) {
            std::error_code createEc;
            std::filesystem::create_directories(candidate, createEc);
            if (createEc)
                throw std::runtime_error("Could not create timelapse folder: " + createEc.message());
            syncStillDirectory(root);
            return candidate;
        }
    }

    throw std::runtime_error("Could not allocate a unique timelapse folder.");
}

std::filesystem::path timelapseFrameBasePath(const std::string &folderPath, uint64_t frameIndex)
{
    const std::filesystem::path folder(folderPath);
    const std::string sequenceName = folder.filename().string();
    std::ostringstream name;
    if (!sequenceName.empty())
        name << sequenceName << "_";
    name << std::setw(9) << std::setfill('0') << frameIndex;
    return folder / name.str();
}

#if APERTARCORE_HAS_LIBCAMERA

constexpr uint32_t kPreviewWidth = 1280;
constexpr uint32_t kPreviewHeight = 720;
constexpr uint32_t kDefaultH264EncodeWidth = 2560;
constexpr uint32_t kDefaultH264EncodeHeight = 1440;
constexpr unsigned int kConfiguredBufferCount = 4;
// Clear HDR raw is unpacked 16-bit (16.9 MB per buffer on the CPU-cached heap).
// libcamera's thread holds one buffer for its byte swap and stats, the completion
// callback holds one for the copy, so the CFE needs more than two left to queue.
constexpr unsigned int kClearHdrBufferCount = 8;
constexpr int kPhotoJpegQuality = 92;

unsigned int unsignedEnvValue(const char *name,
                              unsigned int defaultValue,
                              unsigned int minimumValue,
                              unsigned int maximumValue)
{
    if (const char *value = std::getenv(name); value && *value) {
        char *end = nullptr;
        const unsigned long parsed = std::strtoul(value, &end, 10);
        if (end && *end == '\0' && parsed >= minimumValue)
            return static_cast<unsigned int>(std::min<unsigned long>(parsed, maximumValue));
    }
    return defaultValue;
}

bool boolEnvValue(const char *name, bool defaultValue)
{
    if (const char *value = std::getenv(name); value && *value) {
        std::string normalized;
        for (char ch : std::string(value))
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        if (normalized == "1" ||
            normalized == "true" ||
            normalized == "yes" ||
            normalized == "on") {
            return true;
        }
        if (normalized == "0" ||
            normalized == "false" ||
            normalized == "no" ||
            normalized == "off") {
            return false;
        }
    }
    return defaultValue;
}

#endif // APERTARCORE_HAS_LIBCAMERA

// Pure helpers shared with the build without libcamera (--simulate): the tuning file checks and,
// further down in the other unguarded spans, the sensor model (families, modes, fps and ISO limits and the
// settings sanitiser) that the CameraController methods outside the libcamera half call.
std::string normalizeTuningFilePath(std::string value)
{
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char ch) {
        return !std::isspace(ch);
    }));
    value.erase(std::find_if(value.rbegin(), value.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base(), value.end());
    if (value.rfind("file://", 0) == 0)
        value.erase(0, 7);
    if (value.empty())
        return {};

    std::error_code ec;
    return std::filesystem::weakly_canonical(std::filesystem::path(value), ec).string();
}

bool validateTuningFilePath(const std::string &path, std::string *error)
{
    if (path.empty())
        return true;

    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (!std::filesystem::exists(fsPath, ec) || ec) {
        if (error)
            *error = "Tuning file does not exist: " + path;
        return false;
    }
    if (!std::filesystem::is_regular_file(fsPath, ec) || ec) {
        if (error)
            *error = "Tuning file is not a regular file: " + path;
        return false;
    }
    if (fsPath.extension() != ".json" && fsPath.extension() != ".JSON") {
        if (error)
            *error = "Tuning file must be a .json file.";
        return false;
    }
    std::ifstream input(path);
    if (!input.is_open()) {
        if (error)
            *error = "Tuning file is not readable: " + path;
        return false;
    }
    return tuning::compatibleFile(fsPath, tuning::nativePipeline(), error);
}

void applyProcessTuningFile(const std::string &path)
{
    // RAW calibration must always read the original sensor tuning, not an ISP log derivative.
    ::unsetenv("APERTAR_SENSOR_TUNING_FILE");
    if (path.empty()) {
        ::unsetenv("LIBCAMERA_RPI_TUNING_FILE");
        return;
    }
    ::setenv("LIBCAMERA_RPI_TUNING_FILE", path.c_str(), 1);
    ::setenv("APERTAR_SENSOR_TUNING_FILE", path.c_str(), 1);
}


#if APERTARCORE_HAS_LIBCAMERA
unsigned int h264CameraBufferCount()
{
    const unsigned int defaultCount = recordingCapabilities().hardwareH264 ? 4u : 6u;
    return unsignedEnvValue("APERTAR_H264_CAMERA_BUFFERS", defaultCount, 3, 12);
}

unsigned int proresCameraBufferCount()
{
    // Cover frame-thread borrows, the worker/queue, and camera pipeline headroom.
    return unsignedEnvValue("APERTAR_PRORES_CAMERA_BUFFERS", 12, 8, 32);
}

// Raw (cDNG/MLV) camera buffers. Every buffer is attached to its own libcamera
// request, so this is also the number of requests in flight.
unsigned int rawCameraBufferCount(bool clearHdr)
{
    const unsigned int base = clearHdr ? kClearHdrBufferCount : kConfiguredBufferCount;
    // Spikier filesystems (exFAT/FAT/NTFS allocate a directory entry per frame)
    // get two more buffers of cushion, as Cinemate's profiles do (8 ext4 /
    // 10 exFAT-NTFS). The env override still wins over everything.
    // The media tuning file's raw_buffers (an absolute count) comes between the env override and
    // base + extra (extra already carries the file's extra_raw_buffers through the media profile).
    const unsigned int extra = mediaExtraRawBuffersForConfiguredRoot();
    const MediaTune tune = mediaTuneForConfiguredRoot();
    const unsigned int fallback = tune.rawBuffers ? *tune.rawBuffers : std::min(16u, base + extra);
    return unsignedEnvValue("APERTAR_RAW_CAMERA_BUFFERS", fallback, 3, 16);
}

bool photoFormatWritesDng(PhotoCaptureFormat format)
{
    return format == PhotoCaptureFormat::Dng ||
           format == PhotoCaptureFormat::DngJpeg ||
           format == PhotoCaptureFormat::DngPng ||
           format == PhotoCaptureFormat::DngTiff;
}

bool photoFormatWritesPreview(PhotoCaptureFormat format)
{
    return format == PhotoCaptureFormat::Jpeg ||
           format == PhotoCaptureFormat::Png ||
           format == PhotoCaptureFormat::Tiff ||
           format == PhotoCaptureFormat::DngJpeg ||
           format == PhotoCaptureFormat::DngPng ||
           format == PhotoCaptureFormat::DngTiff;
}

bool photoFormatIsTimelapseSafe(PhotoCaptureFormat format)
{
    return format == PhotoCaptureFormat::Dng ||
           format == PhotoCaptureFormat::Jpeg ||
           format == PhotoCaptureFormat::Png ||
           format == PhotoCaptureFormat::Tiff;
}

void setStillError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

void appendLe16(std::vector<uint8_t> &bytes, uint16_t value)
{
    bytes.push_back(static_cast<uint8_t>(value & 0xffu));
    bytes.push_back(static_cast<uint8_t>((value >> 8) & 0xffu));
}

void appendLe32(std::vector<uint8_t> &bytes, uint32_t value)
{
    bytes.push_back(static_cast<uint8_t>(value & 0xffu));
    bytes.push_back(static_cast<uint8_t>((value >> 8) & 0xffu));
    bytes.push_back(static_cast<uint8_t>((value >> 16) & 0xffu));
    bytes.push_back(static_cast<uint8_t>((value >> 24) & 0xffu));
}

void appendBe32(std::vector<uint8_t> &bytes, uint32_t value)
{
    bytes.push_back(static_cast<uint8_t>((value >> 24) & 0xffu));
    bytes.push_back(static_cast<uint8_t>((value >> 16) & 0xffu));
    bytes.push_back(static_cast<uint8_t>((value >> 8) & 0xffu));
    bytes.push_back(static_cast<uint8_t>(value & 0xffu));
}

bool writeBytesAtomically(const std::filesystem::path &finalPath,
                          const std::vector<uint8_t> &bytes,
                          std::string *error)
{
    if (bytes.empty()) {
        setStillError(error, "Encoded still image is empty.");
        return false;
    }

    try {
        AtomicStillFile output(finalPath);
        output.write(bytes.data(), bytes.size());
        output.commit(bytes.size());
    } catch (const std::exception &e) {
        setStillError(error, e.what());
        return false;
    }

    return true;
}

uint32_t pngCrc32(const uint8_t *data, size_t size, uint32_t crc = 0xffffffffu)
{
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return crc;
}

uint32_t adler32(const std::vector<uint8_t> &bytes)
{
    constexpr uint32_t kMod = 65521u;
    uint32_t a = 1;
    uint32_t b = 0;
    for (uint8_t byte : bytes) {
        a = (a + byte) % kMod;
        b = (b + a) % kMod;
    }
    return (b << 16) | a;
}

void appendPngChunk(std::vector<uint8_t> &png, const char type[4], const std::vector<uint8_t> &payload)
{
    appendBe32(png, static_cast<uint32_t>(payload.size()));
    const size_t typeOffset = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), payload.begin(), payload.end());
    uint32_t crc = pngCrc32(png.data() + typeOffset, 4 + payload.size());
    appendBe32(png, crc ^ 0xffffffffu);
}

std::vector<uint8_t> zlibStoredStream(const std::vector<uint8_t> &raw)
{
    std::vector<uint8_t> out;
    out.reserve(raw.size() + (raw.size() / 65535u + 1u) * 5u + 6u);
    out.push_back(0x78);
    out.push_back(0x01);

    size_t offset = 0;
    while (offset < raw.size()) {
        const size_t blockSize = std::min<size_t>(65535, raw.size() - offset);
        const bool finalBlock = offset + blockSize >= raw.size();
        out.push_back(finalBlock ? 0x01 : 0x00);
        appendLe16(out, static_cast<uint16_t>(blockSize));
        appendLe16(out, static_cast<uint16_t>(~static_cast<uint16_t>(blockSize)));
        out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(offset),
                   raw.begin() + static_cast<std::ptrdiff_t>(offset + blockSize));
        offset += blockSize;
    }

    appendBe32(out, adler32(raw));
    return out;
}

void appendTiffEntry(std::vector<uint8_t> &tiff,
                     uint16_t tag,
                     uint16_t type,
                     uint32_t count,
                     uint32_t valueOrOffset)
{
    appendLe16(tiff, tag);
    appendLe16(tiff, type);
    appendLe32(tiff, count);
    appendLe32(tiff, valueOrOffset);
}

struct ProcessedRgbStill {
    std::vector<uint16_t> rgb;
    uint32_t width = 0;
    uint32_t height = 0;

    bool valid() const
    {
        return width > 0 && height > 0 &&
               rgb.size() == static_cast<size_t>(width) * static_cast<size_t>(height) * 3u;
    }
};

int rawBitDepthValue(RawBitDepth bitDepth)
{
    switch (bitDepth) {
    case RawBitDepth::Bits8: return 8;
    case RawBitDepth::Bits10: return 10;
    case RawBitDepth::Bits12: return 12;
    case RawBitDepth::Bits16: return 16;
    }
    return 12;
}

// Clear HDR 12-bit mode written as cDNG: stored as the sensor's 12-bit codes plus the expansion as a
// LinearizationTable. MLV has no table, so it keeps libcamera's linear 16-bit samples; so does the 16-bit
// mode, which is linear at the sensor.
bool clearHdrStoresCodes12(const CaptureSettings &settings)
{
    return settings.clearHdr && !settings.photoModeEnabled && settings.rawBitDepth == 12 &&
           settings.recordingFormat == RecordingFormat::Cdng;
}

// Packs libcamera's linear Clear HDR samples (unpacked, 16-bit containers) back into 12-bit codes, in place.
void compressClearHdrFrame(uint8_t *data, size_t size, uint32_t width, uint32_t height, uint32_t stride)
{
    const auto &lut = ccmp::compressionLut();
    for (uint32_t y = 0; y < height; ++y) {
        const size_t offset = static_cast<size_t>(y) * stride;
        if (offset + static_cast<size_t>(width) * 2u > size)
            break;
        auto *row = reinterpret_cast<uint16_t *>(data + offset);
        for (uint32_t x = 0; x < width; ++x)
            row[x] = lut[row[x]];
    }
}

// One take's CineMate Log, built once when the take starts (buildCdngLogTake) and then only read: by the
// copy workers for cDNG, by the Lossy encoders for Lossy DNG.
struct CdngLogTake {
    cdnglog::Params params;           // the linear domain: source depth, black and white; targetBits is the stored depth
    cdnglog::Tables tables;           // forward (2^source) and inverse (2^target, the LinearizationTable)
    std::vector<uint16_t> copyTable;  // cDNG only: containerTable() for the copy worker; empty for Lossy DNG
    RawBitDepth viewDepth = RawBitDepth::Bits12;  // the frame view's bitDepth that copyTable expects
    bool codes12 = false;             // Clear HDR 12-bit: the stream is mapped through the CCMP codes
    bool pisp = false;                // SDR cDNG from a PiSP-compressed stream: decoded to 16-bit, then mapped
};

// SDR cDNG with Log from a PiSP-compressed stream (every SDR mode on the Pi 5): each row is decoded to MSB-aligned
// 16-bit samples and looked up in the take's table (which shifts them to the source depth first), so the frame
// leaves as unpacked 16-bit containers of the stored depth, like the Clear HDR 16-bit Log path. src is the
// copied compressed frame, dst holds width x height x 2 bytes. Returns false when the copy is short.
bool decodePispLogFrame(const uint8_t *src, size_t size, uint32_t width, uint32_t height, uint32_t stride,
                        uint8_t *dst, const uint16_t *table)
{
    const size_t rowBytes = ((static_cast<size_t>(width) + 7u) / 8u) * 8u;
    for (uint32_t y = 0; y < height; ++y) {
        const size_t offset = static_cast<size_t>(y) * stride;
        if (offset + rowBytes > size)
            return false;
        auto *row = reinterpret_cast<uint16_t *>(dst + static_cast<size_t>(y) * width * 2u);
        CdngEncoder::decodePispRowToMsb16(src + offset, row, width);
        cdnglog::applyTable(row, width, table);
    }
    return true;
}

// Applies the take's table to a frame copy in place, row by row (the stride can pad past the width).
void applyCdngLogFrame(uint8_t *data, size_t size, uint32_t width, uint32_t height, uint32_t stride,
                       const uint16_t *table)
{
    for (uint32_t y = 0; y < height; ++y) {
        const size_t offset = static_cast<size_t>(y) * stride;
        if (offset + static_cast<size_t>(width) * 2u > size)
            break;
        cdnglog::applyTable(reinterpret_cast<uint16_t *>(data + offset), width, table);
    }
}

RawBitDepth storageRawBitDepthForSettings(const CaptureSettings &settings)
{
    // Clear HDR: libcamera hands over linear 16-bit samples in both sensor modes (it expands the 12-bit
    // mode in software, black 3200, white 65520). Keeping only the low 12 bits would wrap the highs.
    if (settings.clearHdr)
        return clearHdrStoresCodes12(settings) ? RawBitDepth::Bits12 : RawBitDepth::Bits16;
    switch (normalizeRawBitDepth(settings.rawBitDepth)) {
    case 8: return RawBitDepth::Bits8;
    case 10: return RawBitDepth::Bits10;
    case 16: return RawBitDepth::Bits16;
    default: return RawBitDepth::Bits12;
    }
}

size_t packedCsi2RowBytes(uint32_t width, int bits)
{
    return (static_cast<size_t>(width) * static_cast<size_t>(bits) + 7u) / 8u;
}

uint16_t readLe16Sample(const uint8_t *src)
{
    return static_cast<uint16_t>(src[0] | (static_cast<uint16_t>(src[1]) << 8));
}

uint8_t unpackedBytesPerSampleForTransport(RawBitDepth bitDepth)
{
    return bitDepth == RawBitDepth::Bits8 ? 1u : 2u;
}

uint8_t unpackedBytesPerSampleForFrame(const RawFrameView &frame)
{
    if (frame.unpackedBytesPerSample == 1u || frame.unpackedBytesPerSample == 2u)
        return frame.unpackedBytesPerSample;
    return unpackedBytesPerSampleForTransport(frame.bitDepth);
}

uint32_t readLe32Sample(const uint8_t *src)
{
    return static_cast<uint32_t>(src[0])
        | (static_cast<uint32_t>(src[1]) << 8)
        | (static_cast<uint32_t>(src[2]) << 16)
        | (static_cast<uint32_t>(src[3]) << 24);
}

uint16_t pispStillDequantize(uint16_t q, int qmode)
{
    switch (qmode) {
    case 0:
        return static_cast<uint16_t>((q < 320) ? (16 * q) : (32 * (q - 160)));
    case 1:
        return static_cast<uint16_t>(std::min<uint32_t>(65535u, 64u * q));
    case 2:
        return static_cast<uint16_t>(std::min<uint32_t>(65535u, 128u * q));
    default:
        return static_cast<uint16_t>((q < 94) ? (256 * q) : std::min<uint32_t>(65535u, 512u * (q - 47)));
    }
}

uint16_t pispStillPostprocess(uint16_t value)
{
    constexpr uint16_t kPispCompressOffset = 2048;
    return static_cast<uint16_t>(std::min<int>(0xffff, value + kPispCompressOffset));
}

void decodePispStillSubBlock(uint16_t *dst, uint32_t word)
{
    const int qmode = word & 3;
    const int field0 = (word >> 2) & 511;
    const int field1 = (word >> 11) & 127;
    const int field2 = (word >> 18) & 127;
    const int field3 = (word >> 25) & 127;

    if (qmode == 0 || qmode == 1) {
        const bool upper = field1 >= 64;
        const int q1 = upper ? field0 : field0 + 64 - field1;
        const int q2 = upper ? field0 + field1 - 64 : field0;
        const int q0 = std::max(0, q1 - 64) + field2;
        const int q3 = std::max(0, q2 - 64) + field3;
        dst[0] = pispStillDequantize(static_cast<uint16_t>(q0), qmode);
        dst[2] = pispStillDequantize(static_cast<uint16_t>(q1), qmode);
        dst[4] = pispStillDequantize(static_cast<uint16_t>(q2), qmode);
        dst[6] = pispStillDequantize(static_cast<uint16_t>(q3), qmode);
        return;
    }

    if (qmode == 2) {
        int q1 = 0;
        int q2 = 0;
        if (field0 >= 384) {
            q1 = field0;
            q2 = field1 + 384;
        } else {
            q1 = (field1 >= 64) ? field0 : field0 + 64 - field1;
            q2 = (field1 >= 64) ? field0 + field1 - 64 : field0;
        }
        const int p1 = std::min(384, std::max(0, q1 - 64));
        const int p2 = std::min(384, std::max(0, q2 - 64));
        dst[0] = pispStillDequantize(static_cast<uint16_t>(p1 + field2), 2);
        dst[2] = pispStillDequantize(static_cast<uint16_t>(q1), 2);
        dst[4] = pispStillDequantize(static_cast<uint16_t>(q2), 2);
        dst[6] = pispStillDequantize(static_cast<uint16_t>(p2 + field3), 2);
        return;
    }

    const int pack0 = (word >> 2) & 32767;
    const int pack1 = (word >> 17) & 32767;
    const int q0 = (pack0 & 15) + 16 * ((pack0 >> 8) / 11);
    const int q1 = (pack0 >> 4) % 176;
    const int q2 = (pack1 & 15) + 16 * ((pack1 >> 8) / 11);
    const int q3 = (pack1 >> 4) % 176;
    dst[0] = pispStillDequantize(static_cast<uint16_t>(q0), 3);
    dst[2] = pispStillDequantize(static_cast<uint16_t>(q1), 3);
    dst[4] = pispStillDequantize(static_cast<uint16_t>(q2), 3);
    dst[6] = pispStillDequantize(static_cast<uint16_t>(q3), 3);
}

void decodePispStillBlockTo12(const uint8_t *src, uint16_t *dst, uint32_t count)
{
    uint16_t working[8]{};
    decodePispStillSubBlock(working, readLe32Sample(src));
    decodePispStillSubBlock(working + 1, readLe32Sample(src + 4));
    for (int i = 0; i < 8; ++i)
        working[i] = pispStillPostprocess(working[i]);
    for (uint32_t i = 0; i < count; ++i)
        dst[i] = static_cast<uint16_t>(working[i] >> 4);
}

bool unpackRawFrameToBayer(const RawFrameView &frame,
                           std::vector<uint16_t> *bayer,
                           int *sampleBits,
                           std::string *error)
{
    if (!frame.data || frame.width == 0 || frame.height == 0 || frame.stride == 0) {
        setStillError(error, "Raw still frame has invalid geometry.");
        return false;
    }
    if (!bayer || !sampleBits) {
        setStillError(error, "Raw still decode target is missing.");
        return false;
    }

    const size_t pixelCount = static_cast<size_t>(frame.width) * static_cast<size_t>(frame.height);
    bayer->assign(pixelCount, 0);
    int bits = rawBitDepthValue(frame.bitDepth);

    for (uint32_t y = 0; y < frame.height; ++y) {
        const size_t rowOffset = static_cast<size_t>(y) * static_cast<size_t>(frame.stride);
        if (rowOffset >= frame.size) {
            setStillError(error, "Raw still frame ended before all rows were decoded.");
            return false;
        }
        const uint8_t *src = frame.data + rowOffset;
        const size_t rowAvailable = std::min<size_t>(frame.stride, frame.size - rowOffset);
        uint16_t *dst = bayer->data() + (static_cast<size_t>(y) * frame.width);

        if (frame.packing == PixelPacking::Csi2Packed) {
            const size_t required = packedCsi2RowBytes(frame.width, bits);
            if (rowAvailable < required) {
                setStillError(error, "Packed raw row is shorter than expected.");
                return false;
            }
            if (bits == 10)
                Csi2RawConverter::unpack10Row(src, dst, frame.width);
            else if (bits == 12)
                Csi2RawConverter::unpack12Row(src, dst, frame.width);
            else {
                setStillError(error, "Packed raw bit depth is not supported for processed stills.");
                return false;
            }
        } else if (frame.packing == PixelPacking::Unpacked) {
            const size_t bytesPerSample = unpackedBytesPerSampleForFrame(frame);
            const size_t required = static_cast<size_t>(frame.width) * bytesPerSample;
            if (rowAvailable < required) {
                setStillError(error, "Unpacked raw row is shorter than expected.");
                return false;
            }
            if (bytesPerSample == 1u) {
                for (uint32_t x = 0; x < frame.width; ++x)
                    dst[x] = src[x];
            } else {
                const uint16_t validMask = bits >= 16
                    ? 0xffffu
                    : static_cast<uint16_t>((1u << static_cast<uint32_t>(bits)) - 1u);
                for (uint32_t x = 0; x < frame.width; ++x) {
                    const uint16_t sample = readLe16Sample(src + (static_cast<size_t>(x) * 2u));
                    dst[x] = bits == 8
                        ? static_cast<uint16_t>(sample >> 8)
                        : static_cast<uint16_t>(sample & validMask);
                }
            }
        } else if (frame.packing == PixelPacking::PispCompressed1) {
            bits = 12;
            const size_t required = ((static_cast<size_t>(frame.width) + 7u) / 8u) * 8u;
            if (rowAvailable < required) {
                setStillError(error, "PiSP compressed raw row is shorter than expected.");
                return false;
            }
            uint32_t x = 0;
            for (; x + 7u < frame.width; x += 8u, src += 8u)
                decodePispStillBlockTo12(src, dst + x, 8u);
            if (x < frame.width)
                decodePispStillBlockTo12(src, dst + x, frame.width - x);
        } else {
            setStillError(error, "Unsupported raw packing for processed still.");
            return false;
        }
    }

    *sampleBits = bits;
    return true;
}

int bayerColorAt(BayerPattern pattern, uint32_t x, uint32_t y)
{
    const bool evenX = (x & 1u) == 0;
    const bool evenY = (y & 1u) == 0;

    switch (pattern) {
    case BayerPattern::RGGB:
        if (evenY) return evenX ? 0 : 1;
        return evenX ? 1 : 2;
    case BayerPattern::GRBG:
        if (evenY) return evenX ? 1 : 0;
        return evenX ? 2 : 1;
    case BayerPattern::GBRG:
        if (evenY) return evenX ? 1 : 2;
        return evenX ? 0 : 1;
    case BayerPattern::BGGR:
        if (evenY) return evenX ? 2 : 1;
        return evenX ? 1 : 0;
    case BayerPattern::Monochrome:
        return 1;
    }
    return 0;
}

bool processRawFrameToRgbStill(const RawFrameView &frame,
                               const CdngEncoder::Metadata &metadata,
                               const StillRenderSettings &rendering,
                               ProcessedRgbStill *image,
                               std::string *error)
{
    std::vector<uint16_t> bayer;
    int bits = 12;
    if (!unpackRawFrameToBayer(frame, &bayer, &bits, error))
        return false;

    if (!image) {
        setStillError(error, "Processed still target is missing.");
        return false;
    }

    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    image->width = width;
    image->height = height;
    image->rgb.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u, 0);

    const float maxSample = bits >= 16 ? 65535.0f : static_cast<float>((1u << bits) - 1u);
    const auto blackIndices = blackLevelCfaIndices(frame.bayerPattern);
    std::array<float, 4> black{};
    std::array<float, 4> range{};
    for (size_t i = 0; i < black.size(); ++i) {
        black[i] = blackLevelForSampleBits(
            metadata.hasBlackLevels ? metadata.blackLevels[blackIndices[i]] : 0.0f,
            static_cast<unsigned>(bits), metadata.blackLevelsOnContainerScale);
        range[i] = std::max(1.0f, maxSample - black[i]);
    }
    const bool monochrome = frame.bayerPattern == BayerPattern::Monochrome;
    StillRenderSettings effectiveRendering = rendering;
    if (monochrome) effectiveRendering.ccm = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    const StillColorTransform transform(effectiveRendering, monochrome ? 1.0f : metadata.colourGains[0],
                                         monochrome ? 1.0f : metadata.colourGains[1], metadata.digitalGain);

    auto sample = [&](int x, int y) -> float {
        x = std::clamp(x, 0, static_cast<int>(width) - 1);
        y = std::clamp(y, 0, static_cast<int>(height) - 1);
        const uint16_t raw = bayer[(static_cast<size_t>(y) * width) + static_cast<size_t>(x)];
        const unsigned channel = ((y & 1) << 1) | (x & 1);
        return std::clamp((static_cast<float>(raw) - black[channel]) / range[channel], 0.0f, 1.0f);
    };

    auto avg2 = [&](float a, float b) {
        return (a + b) * 0.5f;
    };
    auto avg4 = [&](float a, float b, float c, float d) {
        return (a + b + c + d) * 0.25f;
    };

    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            float r = 0.0f;
            float g = 0.0f;
            float b = 0.0f;
            const int color = bayerColorAt(frame.bayerPattern, x, y);

            if (monochrome) {
                r = g = b = sample(static_cast<int>(x), static_cast<int>(y));
            } else if (color == 0) {
                r = sample(static_cast<int>(x), static_cast<int>(y));
                g = avg4(sample(static_cast<int>(x) - 1, static_cast<int>(y)),
                         sample(static_cast<int>(x) + 1, static_cast<int>(y)),
                         sample(static_cast<int>(x), static_cast<int>(y) - 1),
                         sample(static_cast<int>(x), static_cast<int>(y) + 1));
                b = avg4(sample(static_cast<int>(x) - 1, static_cast<int>(y) - 1),
                         sample(static_cast<int>(x) + 1, static_cast<int>(y) - 1),
                         sample(static_cast<int>(x) - 1, static_cast<int>(y) + 1),
                         sample(static_cast<int>(x) + 1, static_cast<int>(y) + 1));
            } else if (color == 2) {
                b = sample(static_cast<int>(x), static_cast<int>(y));
                g = avg4(sample(static_cast<int>(x) - 1, static_cast<int>(y)),
                         sample(static_cast<int>(x) + 1, static_cast<int>(y)),
                         sample(static_cast<int>(x), static_cast<int>(y) - 1),
                         sample(static_cast<int>(x), static_cast<int>(y) + 1));
                r = avg4(sample(static_cast<int>(x) - 1, static_cast<int>(y) - 1),
                         sample(static_cast<int>(x) + 1, static_cast<int>(y) - 1),
                         sample(static_cast<int>(x) - 1, static_cast<int>(y) + 1),
                         sample(static_cast<int>(x) + 1, static_cast<int>(y) + 1));
            } else {
                g = sample(static_cast<int>(x), static_cast<int>(y));
                const bool horizontalRed =
                    bayerColorAt(frame.bayerPattern, x > 0 ? x - 1u : x, y) == 0 ||
                    bayerColorAt(frame.bayerPattern, x + 1u < width ? x + 1u : x, y) == 0;
                if (horizontalRed) {
                    r = avg2(sample(static_cast<int>(x) - 1, static_cast<int>(y)),
                             sample(static_cast<int>(x) + 1, static_cast<int>(y)));
                    b = avg2(sample(static_cast<int>(x), static_cast<int>(y) - 1),
                             sample(static_cast<int>(x), static_cast<int>(y) + 1));
                } else {
                    r = avg2(sample(static_cast<int>(x), static_cast<int>(y) - 1),
                             sample(static_cast<int>(x), static_cast<int>(y) + 1));
                    b = avg2(sample(static_cast<int>(x) - 1, static_cast<int>(y)),
                             sample(static_cast<int>(x) + 1, static_cast<int>(y)));
                }
            }

            const size_t out = ((static_cast<size_t>(y) * width) + x) * 3u;
            const auto rgb = transform.render(r, g, b);
            std::copy(rgb.begin(), rgb.end(), image->rgb.begin() + out);
        }
    }

    return image->valid();
}

bool prepare16BitDngStillFrame(const RawFrameView &sourceFrame,
                               const CdngEncoder::Metadata &sourceMetadata,
                               std::vector<uint8_t> *raw16Bytes,
                               RawFrameView *dngFrame,
                               CdngEncoder::Metadata *dngMetadata,
                               std::string *error)
{
    std::vector<uint16_t> bayer;
    int sourceBits = 12;
    if (!unpackRawFrameToBayer(sourceFrame, &bayer, &sourceBits, error))
        return false;

    if (!raw16Bytes || !dngFrame || !dngMetadata) {
        setStillError(error, "16-bit DNG still target is missing.");
        return false;
    }

    const uint32_t maxSource = sourceBits >= 16
        ? 65535u
        : ((1u << static_cast<uint32_t>(sourceBits)) - 1u);
    raw16Bytes->resize(bayer.size() * 2u);
    for (size_t i = 0; i < bayer.size(); ++i) {
        const uint32_t sample = sourceBits >= 16
            ? std::min<uint32_t>(bayer[i], 65535u)
            : ((static_cast<uint32_t>(bayer[i]) * 65535u) + (maxSource / 2u)) / maxSource;
        (*raw16Bytes)[(i * 2u) + 0u] = static_cast<uint8_t>(sample & 0xffu);
        (*raw16Bytes)[(i * 2u) + 1u] = static_cast<uint8_t>((sample >> 8) & 0xffu);
    }

    *dngFrame = sourceFrame;
    dngFrame->data = raw16Bytes->data();
    dngFrame->size = raw16Bytes->size();
    dngFrame->stride = sourceFrame.width * 2u;
    dngFrame->bitDepth = RawBitDepth::Bits16;
    dngFrame->unpackedBytesPerSample = 2u;
    dngFrame->packing = PixelPacking::Unpacked;

    *dngMetadata = sourceMetadata;
    if (dngMetadata->hasBlackLevels && maxSource > 0u) {
        for (float &blackLevel : dngMetadata->blackLevels) {
            const float sourceBlack = blackLevelForSampleBits(
                blackLevel, static_cast<unsigned>(sourceBits),
                sourceMetadata.blackLevelsOnContainerScale);
            const float scaled = sourceBlack * 65535.0f / static_cast<float>(maxSource);
            blackLevel = std::clamp(scaled, 0.0f, 65535.0f);
        }
    }
    dngMetadata->blackLevelsOnContainerScale = true;

    return true;
}

void embedStillJpegColorProfile(std::vector<uint8_t> &bytes)
{
    if (bytes.size() < 2 || bytes[0] != 0xff || bytes[1] != 0xd8)
        return;
    static_assert(sizeof(kStillSrgbProfile) + 16 <= 65535);
    std::vector<uint8_t> marker{0xff, 0xe2};
    const uint16_t length = sizeof(kStillSrgbProfile) + 16;
    marker.push_back(static_cast<uint8_t>(length >> 8));
    marker.push_back(static_cast<uint8_t>(length & 0xff));
    const uint8_t signature[] = {'I','C','C','_','P','R','O','F','I','L','E',0,1,1};
    marker.insert(marker.end(), std::begin(signature), std::end(signature));
    marker.insert(marker.end(), std::begin(kStillSrgbProfile), std::end(kStillSrgbProfile));
    bytes.insert(bytes.begin() + 2, marker.begin(), marker.end());
}

#if APERTARCORE_HAS_TURBOJPEG
bool encodeProcessedJpeg(const ProcessedRgbStill &image, std::vector<uint8_t> *jpegBytes)
{
    if (!image.valid() || !jpegBytes)
        return false;

    std::vector<uint8_t> rgb8(image.rgb.size());
    for (size_t i = 0; i < image.rgb.size(); ++i)
        rgb8[i] = static_cast<uint8_t>(image.rgb[i] >> 8);

    tjhandle compressor = tjInitCompress();
    if (!compressor)
        return false;

    unsigned char *compressed = nullptr;
    unsigned long compressedSize = 0;
    const int rc = tjCompress2(compressor,
                               rgb8.data(),
                               static_cast<int>(image.width),
                               0,
                               static_cast<int>(image.height),
                               TJPF_RGB,
                               &compressed,
                               &compressedSize,
                               TJSAMP_420,
                               kPhotoJpegQuality,
                               TJFLAG_FASTDCT);

    const bool ok = (rc == 0 && compressed && compressedSize > 0);
    if (ok)
        jpegBytes->assign(compressed, compressed + compressedSize);

    if (ok)
        embedStillJpegColorProfile(*jpegBytes);

    if (compressed)
        tjFree(compressed);
    tjDestroy(compressor);
    return ok;
}
#elif APERTARCORE_HAS_JPEG
bool encodeProcessedJpeg(const ProcessedRgbStill &image, std::vector<uint8_t> *jpegBytes)
{
    if (!image.valid() || !jpegBytes)
        return false;

    std::vector<uint8_t> rgb8(image.rgb.size());
    for (size_t i = 0; i < image.rgb.size(); ++i)
        rgb8[i] = static_cast<uint8_t>(image.rgb[i] >> 8);

    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    unsigned char *compressed = nullptr;
    unsigned long compressedSize = 0;
    jpeg_mem_dest(&cinfo, &compressed, &compressedSize);

    cinfo.image_width = image.width;
    cinfo.image_height = image.height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, kPhotoJpegQuality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = rgb8.data() + (static_cast<size_t>(cinfo.next_scanline) * image.width * 3u);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    const bool ok = compressed && compressedSize > 0;
    if (ok)
        jpegBytes->assign(compressed, compressed + compressedSize);
    if (ok)
        embedStillJpegColorProfile(*jpegBytes);
    jpeg_destroy_compress(&cinfo);
    std::free(compressed);
    return ok;
}
#else
bool encodeProcessedJpeg(const ProcessedRgbStill &, std::vector<uint8_t> *)
{
    return false;
}
#endif

bool encodeProcessedPng(const ProcessedRgbStill &image, std::vector<uint8_t> *pngBytes)
{
    if (!image.valid() || !pngBytes)
        return false;

    std::vector<uint8_t> scanlines;
    scanlines.reserve((static_cast<size_t>(image.width) * 6u + 1u) * image.height);
    for (uint32_t y = 0; y < image.height; ++y) {
        scanlines.push_back(0);
        const uint16_t *row = image.rgb.data() + (static_cast<size_t>(y) * image.width * 3u);
        for (uint32_t x = 0; x < image.width * 3u; ++x) {
            const uint16_t sample = row[x];
            scanlines.push_back(static_cast<uint8_t>(sample >> 8));
            scanlines.push_back(static_cast<uint8_t>(sample & 0xffu));
        }
    }

    pngBytes->clear();
    const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    pngBytes->insert(pngBytes->end(), std::begin(signature), std::end(signature));

    std::vector<uint8_t> ihdr;
    appendBe32(ihdr, image.width);
    appendBe32(ihdr, image.height);
    ihdr.push_back(16);
    ihdr.push_back(2);
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    appendPngChunk(*pngBytes, "IHDR", ihdr);
    appendPngChunk(*pngBytes, "sRGB", {0});
    std::vector<uint8_t> gamma;
    appendBe32(gamma, 45455);
    appendPngChunk(*pngBytes, "gAMA", gamma);

    std::vector<uint8_t> idat = zlibStoredStream(scanlines);
    appendPngChunk(*pngBytes, "IDAT", idat);
    appendPngChunk(*pngBytes, "IEND", {});
    return true;
}

bool encodeProcessedTiff(const ProcessedRgbStill &image, std::vector<uint8_t> *tiffBytes)
{
    if (!image.valid() || !tiffBytes)
        return false;

    constexpr uint16_t kTagCount = 11;
    const uint32_t ifdOffset = 8;
    const uint32_t bitsPerSampleOffset = ifdOffset + 2u + (kTagCount * 12u) + 4u;
    const uint32_t profileOffset = bitsPerSampleOffset + 6u;
    const uint32_t dataOffset = profileOffset + sizeof(kStillSrgbProfile);
    const size_t dataSize = image.rgb.size() * 2u;
    if (dataSize > std::numeric_limits<uint32_t>::max())
        return false;

    tiffBytes->clear();
    tiffBytes->reserve(dataOffset + dataSize);
    tiffBytes->push_back('I');
    tiffBytes->push_back('I');
    appendLe16(*tiffBytes, 42);
    appendLe32(*tiffBytes, ifdOffset);

    appendLe16(*tiffBytes, kTagCount);
    appendTiffEntry(*tiffBytes, 256, 4, 1, image.width);
    appendTiffEntry(*tiffBytes, 257, 4, 1, image.height);
    appendTiffEntry(*tiffBytes, 258, 3, 3, bitsPerSampleOffset);
    appendTiffEntry(*tiffBytes, 259, 3, 1, 1);
    appendTiffEntry(*tiffBytes, 262, 3, 1, 2);
    appendTiffEntry(*tiffBytes, 273, 4, 1, dataOffset);
    appendTiffEntry(*tiffBytes, 277, 3, 1, 3);
    appendTiffEntry(*tiffBytes, 278, 4, 1, image.height);
    appendTiffEntry(*tiffBytes, 279, 4, 1, static_cast<uint32_t>(dataSize));
    appendTiffEntry(*tiffBytes, 284, 3, 1, 1);
    appendTiffEntry(*tiffBytes, 34675, 7, sizeof(kStillSrgbProfile), profileOffset);
    appendLe32(*tiffBytes, 0);
    appendLe16(*tiffBytes, 16);
    appendLe16(*tiffBytes, 16);
    appendLe16(*tiffBytes, 16);
    tiffBytes->insert(tiffBytes->end(), std::begin(kStillSrgbProfile), std::end(kStillSrgbProfile));

    for (uint16_t sample : image.rgb)
        appendLe16(*tiffBytes, sample);
    return true;
}

#endif // APERTARCORE_HAS_LIBCAMERA
enum class SensorFamily {
    Unknown,
    Imx294,
    Imx283,
    Imx477,
    Imx577,
    Imx585
};

Resolution h264CaptureResolutionForSensor(SensorFamily sensorFamily)
{
    switch (sensorFamily) {
    case SensorFamily::Imx294:
        return Resolution{ 4144, 2176 };
    case SensorFamily::Imx283:
        return Resolution{ 2736, 1540 };    // the 16:9 size of the 12-bit 2x2 binned readout (2.7K, full width)
    case SensorFamily::Imx585:
        return Resolution{ 3840, 2160 };
    case SensorFamily::Imx577:
        return Resolution{ 4056, 2160 };
    case SensorFamily::Imx477:
        return Resolution{ 2028, 1080 };
    case SensorFamily::Unknown:
        break;
    }

    return Resolution{ 3840, 2160 };
}

Resolution processedVideoCaptureResolutionForSensor(const CaptureSettings &settings,
                                                    SensorFamily sensorFamily)
{
    if (settings.recordingFormat == RecordingFormat::Prores)
        return settings.resolution;
    return h264CaptureResolutionForSensor(sensorFamily);
}

struct SensorModeSelection
{
    Resolution rawResolution{};
#if APERTARCORE_HAS_LIBCAMERA
    libcamera::PixelFormat rawPixelFormat = libcamera::formats::SRGGB12_CSI2P;
#endif
    uint32_t bitDepth = 12;
    std::string dngModel;
};


#if APERTARCORE_HAS_LIBCAMERA
bool controlInfoHas(const libcamera::ControlInfoMap &controlInfo, const libcamera::ControlId &control)
{
    return controlInfo.find(&control) != controlInfo.end();
}

bool intControlSupportsValue(const libcamera::ControlInfoMap &controlInfo,
                             const libcamera::Control<int32_t> &control,
                             int32_t value)
{
    const auto it = controlInfo.find(&control);
    if (it == controlInfo.end())
        return false;

    const std::vector<libcamera::ControlValue> &values = it->second.values();
    if (values.empty())
        return true;

    return std::any_of(values.begin(), values.end(), [value](const libcamera::ControlValue &candidate) {
        return !candidate.isNone() && candidate.get<int32_t>() == value;
    });
}

#if defined(LIBCAMERA_HAS_LIBCAMERA_VENDOR_CONTROLS_AF_MODE)
int32_t afModeControlValue(AutofocusMode mode)
{
    switch (mode) {
    case AutofocusMode::Manual: return libcamera::controls::AfModeManual;
    case AutofocusMode::Auto: return libcamera::controls::AfModeAuto;
    case AutofocusMode::Continuous: return libcamera::controls::AfModeContinuous;
    }
    return libcamera::controls::AfModeContinuous;
}

int32_t afRangeControlValue(AutofocusRange range)
{
    switch (range) {
    case AutofocusRange::Normal: return libcamera::controls::AfRangeNormal;
    case AutofocusRange::Macro: return libcamera::controls::AfRangeMacro;
    case AutofocusRange::Full: return libcamera::controls::AfRangeFull;
    }
    return libcamera::controls::AfRangeNormal;
}

int32_t afSpeedControlValue(AutofocusSpeed speed)
{
    switch (speed) {
    case AutofocusSpeed::Normal: return libcamera::controls::AfSpeedNormal;
    case AutofocusSpeed::Fast: return libcamera::controls::AfSpeedFast;
    }
    return libcamera::controls::AfSpeedNormal;
}

libcamera::Rectangle autofocusWindowRectangle(const CaptureSettings &settings, Resolution reference)
{
    const uint32_t width = std::max<uint32_t>(1, reference.width);
    const uint32_t height = std::max<uint32_t>(1, reference.height);
    const double x = std::clamp(settings.autofocusWindowX, 0.0, 1.0);
    const double y = std::clamp(settings.autofocusWindowY, 0.0, 1.0);
    const double w = std::clamp(settings.autofocusWindowWidth, 0.01, 1.0);
    const double h = std::clamp(settings.autofocusWindowHeight, 0.01, 1.0);

    const int pixelX = static_cast<int>(std::llround(x * width));
    const int pixelY = static_cast<int>(std::llround(y * height));
    const uint32_t pixelW = std::max<uint32_t>(1, static_cast<uint32_t>(std::llround(w * width)));
    const uint32_t pixelH = std::max<uint32_t>(1, static_cast<uint32_t>(std::llround(h * height)));
    return libcamera::Rectangle(pixelX, pixelY, pixelW, pixelH)
        .boundedTo(libcamera::Rectangle(0, 0, width, height));
}
#endif

constexpr uint32_t stillPreviewExposureLimitUs = 66'667;

bool needsLongStillExposure(const CaptureSettings &settings)
{
    return settings.photoModeEnabled && settings.longExposureEnabled && !settings.shutterAuto &&
           settings.shutterUs > stillPreviewExposureLimitUs;
}

std::pair<uint32_t, uint32_t> h264EncodeBounds(const Resolution &, const CaptureSettings &);

libcamera::ControlList controlsForSettings(const CaptureSettings &settings,
                                           SensorFamily sensorFamily,
                                           const libcamera::ControlInfoMap &controlInfo,
                                           Resolution configuredResolution,
                                    const libcamera::ControlList &cameraProperties,
                                    bool monochrome = false, bool stillCapture = false)
{
    libcamera::ControlList controls(controlInfo);

    if (activeIspColorProfile(settings) != ProresColorProfile::Standard) {
        if (controlInfoHas(controlInfo, libcamera::controls::Contrast)) controls.set(libcamera::controls::Contrast, 1.0f);
        if (controlInfoHas(controlInfo, libcamera::controls::Brightness)) controls.set(libcamera::controls::Brightness, 0.0f);
        if (controlInfoHas(controlInfo, libcamera::controls::Saturation)) controls.set(libcamera::controls::Saturation, 1.0f);
    }

    const bool limitedPreview = needsLongStillExposure(settings) && !stillCapture;
    const uint32_t exposureUs = limitedPreview ? stillPreviewExposureLimitUs : settings.shutterUs;
    const int64_t nominalFrameDurationUs = settings.fps > 0.0
        ? static_cast<int64_t>(1000000.0 / settings.fps)
        : 41666;
    const int64_t frameDurationUs = limitedPreview
        ? std::max(nominalFrameDurationUs, int64_t(exposureUs)) : nominalFrameDurationUs;
    int64_t maximumFrameDurationUs = settings.photoModeEnabled && !settings.shutterAuto
        ? std::max(frameDurationUs, int64_t(exposureUs) + (limitedPreview ? 0 : 100000)) : frameDurationUs;
    // Fix A (design §7.3): with the phase lock on, the base pin is {d, d+1} like the lock's own pin, so camera
    // start, fps changes, ramp steps and the still restore keep HBLANK at its minimum and floor to whole lines
    // instead of hopping the line length. With the lock off it stays {d, d}.
    if (settings.fpsPhaseLock && !settings.photoModeEnabled)
        maximumFrameDurationUs = frameDurationUs + 1;
    const int64_t frameDurationRange[2] = { frameDurationUs, maximumFrameDurationUs };
    controls.set(libcamera::controls::FrameDurationLimits,
                 libcamera::Span<const int64_t, 2>(frameDurationRange));
    const bool autoExposure = settings.isoAuto || settings.shutterAuto;
    if (settings.exposureMeteringModes & exposureMeteringBit(settings.exposureMetering)) {
        const int32_t mode = settings.exposureMetering == "spot" ? libcamera::controls::MeteringSpot
            : settings.exposureMetering == "matrix" ? libcamera::controls::MeteringMatrix
            : libcamera::controls::MeteringCentreWeighted;
        if (intControlSupportsValue(controlInfo, libcamera::controls::AeMeteringMode, mode))
            controls.set(libcamera::controls::AeMeteringMode, mode);
    }
    if (const auto ev = controlInfo.find(&libcamera::controls::ExposureValue); ev != controlInfo.end()) {
        const float value = autoExposure ? static_cast<float>(settings.exposureCompensation) : 0.0f;
        controls.set(libcamera::controls::ExposureValue,
            std::clamp(value, ev->second.min().get<float>(), ev->second.max().get<float>()));
    }
    controls.set(libcamera::controls::AeEnable, autoExposure);
    controls.set(libcamera::controls::ExposureTimeMode,
                 settings.shutterAuto
                     ? libcamera::controls::ExposureTimeModeAuto
                     : libcamera::controls::ExposureTimeModeManual);
    controls.set(libcamera::controls::AnalogueGainMode,
                 settings.isoAuto
                     ? libcamera::controls::AnalogueGainModeAuto
                     : libcamera::controls::AnalogueGainModeManual);
    if (!settings.shutterAuto) {
        controls.set(libcamera::controls::ExposureTime,
                     static_cast<int32_t>(std::min<uint32_t>(exposureUs, 0x7fffffff)));
    }
    if (!settings.isoAuto) {
        controls.set(libcamera::controls::AnalogueGain,
                     std::max(1.0f, static_cast<float>(settings.iso) / 100.0f));
    }

    if (monochrome) {
        if (controlInfoHas(controlInfo, libcamera::controls::AwbEnable))
            controls.set(libcamera::controls::AwbEnable, false);
        if (controlInfoHas(controlInfo, libcamera::controls::ColourGains))
            controls.set(libcamera::controls::ColourGains,
                         libcamera::Span<const float, 2>({ 1.0f, 1.0f }));
    } else if (!settings.whiteBalanceAvailable) {
        // Leave uncalibrated/NoIR tuning's native WB behavior unchanged.
    } else if (settings.whiteBalanceAuto) {
        controls.set(libcamera::controls::AwbEnable, true);
    } else {
        controls.set(libcamera::controls::AwbEnable, false);
        // Release explicit gains/CCM, then select calibrated manual Kelvin.
        controls.set(libcamera::controls::ColourGains,
                     libcamera::Span<const float, 2>({ 0.0f, 0.0f }));
        controls.set(libcamera::controls::ColourTemperature,
                     static_cast<int32_t>(settings.whiteBalanceKelvin));
    }

    if (controlInfoHas(controlInfo, libcamera::controls::ScalerCrop)) {
        if (const auto maximum = cameraProperties.get(libcamera::properties::ScalerCropMaximum)) {
            const bool hardwareH264 = !settings.photoModeEnabled && settings.recordingFormat == RecordingFormat::H264 &&
                recordingCapabilities().hardwareH264;
            Resolution cropResolution = settings.resolution;
            if (hardwareH264) {
                const auto [width, height] = h264EncodeBounds(settings.resolution, settings);
                cropResolution = {width, height};
            }
            const auto cropFunction = sensorFamily == SensorFamily::Imx294 && !hardwareH264
                ? centeredRawWindowScalerCrop : centeredPreviewScalerCrop;
            const NativeScalerCrop nativeMaximum{maximum->x, maximum->y, maximum->width, maximum->height};
            std::optional<NativeScalerCrop> crop;
            if (sensorFamily == SensorFamily::Imx283) {
                // The delivered frame is the active picture plus leading-left optical-black columns and
                // trailing-bottom rows: crop to the active part of the runtime maximum, then centre the
                // output aspect inside it.
                crop = activeAreaScalerCrop(configuredResolution.width, configuredResolution.height,
                                            settings.resolution.width, settings.resolution.height, nativeMaximum);
                if (crop)
                    crop = centeredPreviewScalerCrop(settings.resolution.width, settings.resolution.height,
                                                     cropResolution.width, cropResolution.height, *crop);
            } else {
                crop = cropFunction(configuredResolution.width, configuredResolution.height,
                                    cropResolution.width, cropResolution.height, nativeMaximum);
            }
            if (crop) {
                controls.set(libcamera::controls::ScalerCrop,
                    libcamera::Rectangle(crop->x, crop->y, crop->width, crop->height).boundedTo(*maximum));
            }
        }
        // Without native bounds, leave the pipeline's default crop alone.
    }

#if defined(LIBCAMERA_HAS_LIBCAMERA_VENDOR_CONTROLS_AF_MODE)
    const int32_t afMode = afModeControlValue(settings.autofocusMode);
    if (intControlSupportsValue(controlInfo, libcamera::controls::AfMode, afMode))
        controls.set(libcamera::controls::AfMode, afMode);

    const int32_t afRange = afRangeControlValue(settings.autofocusRange);
    if (intControlSupportsValue(controlInfo, libcamera::controls::AfRange, afRange))
        controls.set(libcamera::controls::AfRange, afRange);

    const int32_t afSpeed = afSpeedControlValue(settings.autofocusSpeed);
    if (intControlSupportsValue(controlInfo, libcamera::controls::AfSpeed, afSpeed))
        controls.set(libcamera::controls::AfSpeed, afSpeed);

    if (controlInfoHas(controlInfo, libcamera::controls::AfMetering) &&
        intControlSupportsValue(controlInfo,
                                libcamera::controls::AfMetering,
                                libcamera::controls::AfMeteringWindows)) {
        controls.set(libcamera::controls::AfMetering, libcamera::controls::AfMeteringWindows);
    }

    if (controlInfoHas(controlInfo, libcamera::controls::AfWindows)) {
        const std::array<libcamera::Rectangle, 1> windows{{
            autofocusWindowRectangle(settings, configuredResolution),
        }};
        controls.set(libcamera::controls::AfWindows,
                     libcamera::Span<const libcamera::Rectangle>(windows));
    }

    // AfTrigger is not part of the settings: Auto scans once when it is chosen (setAutofocusMode) and on autofocusOnce(),
    // and holds in between, so an ISO or shutter change leaves the focus where it is.
#else
    (void)configuredResolution;
#endif

    return controls;
}

std::string cameraIdForLog(const std::shared_ptr<libcamera::Camera> &camera)
{
    return camera ? camera->id() : std::string("<none>");
}

SensorFamily detectSensorFamily(const std::string &cameraId)
{
    std::string lower = cameraId;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });

    if (lower.find("imx577") != std::string::npos)
        return SensorFamily::Imx577;
    if (lower.find("imx477") != std::string::npos)
        return SensorFamily::Imx477;
    if (lower.find("imx294") != std::string::npos)
        return SensorFamily::Imx294;
    if (lower.find("imx283") != std::string::npos)
        return SensorFamily::Imx283;
    if (lower.find("imx585") != std::string::npos)
        return SensorFamily::Imx585;
    return SensorFamily::Unknown;
}

#endif // APERTARCORE_HAS_LIBCAMERA
const char *sensorFamilyName(SensorFamily sensorFamily)
{
    switch (sensorFamily) {
    case SensorFamily::Imx294: return "IMX294";
    case SensorFamily::Imx283: return "IMX283";
    case SensorFamily::Imx477: return "IMX477";
    case SensorFamily::Imx577: return "IMX577";
    case SensorFamily::Imx585: return "IMX585";
    case SensorFamily::Unknown: return "Unknown";
    }
    return "Unknown";
}

#if APERTARCORE_HAS_LIBCAMERA
libcamera::PixelFormat rawPixelFormatForBitDepth(uint32_t bitDepth)
{
    switch (normalizeRawBitDepth(bitDepth)) {
    case 8:
        return libcamera::formats::SRGGB8;
    case 10:
        return libcamera::formats::SRGGB10_CSI2P;
    case 16:
        return libcamera::formats::SRGGB16;
    default:
        return libcamera::formats::SRGGB12_CSI2P;
    }
}

#endif // APERTARCORE_HAS_LIBCAMERA
Resolution imx294ReadoutForActiveResolution(Resolution active, uint32_t bitDepth)
{
    active = normalizedImx294ResolutionForBitDepth(active, bitDepth);
    // Derived windows have incomplete vertical readouts in this driver.
    // Use the original readout and crop its valid pixels in RAW and the ISP.
    if (active.width == 3792 || active.width == 3392)
        return Resolution{3792, 2824};
    if (active.width == 4096 || active.width == 3872)
        return Resolution{normalizeRawBitDepth(bitDepth) == 10 ? 4144u : 4176u, 2176};
    return active;
}

SensorModeSelection sensorModeForRequestedResolution(SensorFamily sensorFamily,
                                                     Resolution requested,
                                                     uint32_t rawBitDepth = 12)
{
    SensorModeSelection selection;
    selection.rawResolution = requested;
#if APERTARCORE_HAS_LIBCAMERA
    selection.rawPixelFormat = rawPixelFormatForBitDepth(rawBitDepth);
#endif
    selection.bitDepth = normalizeRawBitDepth(rawBitDepth);
    selection.dngModel = "Generic";

    switch (sensorFamily) {
    case SensorFamily::Imx294:
        selection.rawResolution = imx294ReadoutForActiveResolution(requested, selection.bitDepth);
        selection.dngModel = "IMX294";
        break;
    case SensorFamily::Imx283:
        selection.bitDepth = selection.bitDepth == 10 ? 10u : 12u;
#if APERTARCORE_HAS_LIBCAMERA
        selection.rawPixelFormat = rawPixelFormatForBitDepth(selection.bitDepth);
#endif
        selection.rawResolution = imx283TransportForActiveResolution(requested, selection.bitDepth);
        selection.dngModel = "IMX283";
        break;
    case SensorFamily::Imx477:
        selection.rawResolution = normalizedImx477Resolution(requested);
        selection.dngModel = "IMX477";
        break;
    case SensorFamily::Imx577:
        if (requested.width == 1332 && requested.height == 990) {
            selection.rawResolution = Resolution{ 1332, 990 };
        } else if ((requested.width == 2028 && requested.height == 1080) ||
                   isImx585LowResolutionAlias(requested)) {
            selection.rawResolution = Resolution{ 2028, 1080 };
        } else if (requested.width == 2028 && requested.height == 1520) {
            selection.rawResolution = Resolution{ 2028, 1520 };
        } else if ((requested.width == 4056 && requested.height == 3040) ||
                   (requested.width == 4056 && requested.height == 2160) ||
                   isImx585HighResolutionAlias(requested)) {
            selection.rawResolution = isImx585HighResolutionAlias(requested)
                ? Resolution{ 4056, 2160 }
                : requested;
        } else {
            selection.rawResolution = Resolution{ 2028, 1080 };
        }
        selection.bitDepth = 12;
        selection.dngModel = "IMX577";
        break;
    case SensorFamily::Imx585: {
        // The delivered frame of the table row: the active picture, plus the optical-black rows in
        // 16-bit Clear HDR (cropped away by shouldUseRequestedActiveRawCrop()). 16-bit is Clear HDR.
        const auto cls = apertar::imx585::classFor(selection.bitDepth, selection.bitDepth == 16);
        if (const auto *mode = imx585ModeForResolution(cls, requested)) {
            const auto transport = apertar::imx585::transportFor(cls, *mode);
            selection.rawResolution = Resolution{ transport.width, transport.height };
        } else {
            selection.rawResolution = Resolution{ 1920, 1080 };
        }
        selection.dngModel = "IMX585-AAQJ1";
        break;
    }
    case SensorFamily::Unknown:
        break;
    }

    return selection;
}

#if APERTARCORE_HAS_LIBCAMERA
SensorModeSelection imx577ModeSelection(Resolution resolution, uint32_t bitDepth)
{
    SensorModeSelection selection;
    selection.rawResolution = resolution;
    selection.rawPixelFormat = rawPixelFormatForBitDepth(bitDepth);
    selection.bitDepth = normalizeRawBitDepth(bitDepth);
    selection.dngModel = "IMX577";
    return selection;
}

bool sameSensorModeSelection(const SensorModeSelection &left, const SensorModeSelection &right)
{
    return left.rawResolution.width == right.rawResolution.width &&
           left.rawResolution.height == right.rawResolution.height &&
           left.rawPixelFormat == right.rawPixelFormat &&
           left.bitDepth == right.bitDepth;
}

std::vector<SensorModeSelection> sensorModeCandidatesForRequestedResolution(SensorFamily sensorFamily,
                                                                            Resolution requested,
                                                                            uint32_t rawBitDepth = 12)
{
    std::vector<SensorModeSelection> candidates;
    auto addCandidate = [&candidates](const SensorModeSelection &candidate) {
        const auto existing = std::find_if(candidates.begin(), candidates.end(),
                                           [&candidate](const SensorModeSelection &item) {
                                               return sameSensorModeSelection(item, candidate);
                                           });
        if (existing == candidates.end())
            candidates.push_back(candidate);
    };

    addCandidate(sensorModeForRequestedResolution(sensorFamily, requested, rawBitDepth));

    if (sensorFamily == SensorFamily::Imx294 || sensorFamily == SensorFamily::Imx283)
        return candidates;

    if (sensorFamily == SensorFamily::Imx477) {
        static constexpr std::array<Resolution, 25> kImx477Modes{{
            { 2028, 1080 },
            { 2028, 1140 },
            { 2028, 1096 },
            { 2028, 1068 },
            { 2028, 1014 },
            { 2028, 922 },
            { 2028, 914 },
            { 2028, 864 },
            { 2028, 848 },
            { 2028, 812 },
            { 2028, 796 },
            { 2028, 1520 },
            { 1332, 990 },
            { 4056, 2160 },
            { 4056, 2280 },
            { 4056, 2192 },
            { 4056, 2136 },
            { 4056, 2028 },
            { 4056, 1844 },
            { 4056, 1828 },
            { 4056, 1728 },
            { 4056, 1696 },
            { 4056, 1624 },
            { 4056, 1592 },
            { 4056, 3040 },
        }};
        for (const Resolution &resolution : kImx477Modes) {
            if (resolution.width == requested.width && resolution.height >= requested.height)
                addCandidate(sensorModeForRequestedResolution(sensorFamily, resolution, rawBitDepth));
        }
        for (const Resolution &resolution : kImx477Modes) {
            if (resolution.width == requested.width && resolution.height < requested.height)
                addCandidate(sensorModeForRequestedResolution(sensorFamily, resolution, rawBitDepth));
        }
        for (const Resolution &resolution : kImx477Modes) {
            if (resolution.width != requested.width)
                addCandidate(sensorModeForRequestedResolution(sensorFamily, resolution, rawBitDepth));
        }
        return candidates;
    }

    if (sensorFamily != SensorFamily::Imx577)
        return candidates;

    static constexpr std::array<Resolution, 5> kImx577FallbackModes{{
        { 2028, 1080 },
        { 1332, 990 },
        { 2028, 1520 },
        { 4056, 2160 },
        { 4056, 3040 },
    }};

    for (const Resolution &resolution : kImx577FallbackModes)
        addCandidate(imx577ModeSelection(resolution, 12));
    for (const Resolution &resolution : kImx577FallbackModes)
        addCandidate(imx577ModeSelection(resolution, 10));
    for (const Resolution &resolution : kImx577FallbackModes)
        addCandidate(imx577ModeSelection(resolution, 8));

    return candidates;
}

#endif // APERTARCORE_HAS_LIBCAMERA
// rawBitDepth and clearHdr pick the IMX585 class (they matter to no other sensor): a size the class
// lacks takes its nearest row.
Resolution normalizedResolutionForSensor(SensorFamily sensorFamily, Resolution requested,
                                         uint32_t rawBitDepth = 12, bool clearHdr = false)
{
    switch (sensorFamily) {
    case SensorFamily::Imx294:
        if (isImx294Resolution(requested))
            return requested;
        if (isImx585HighResolutionAlias(requested) ||
            resolutionMatches(requested, 4056, 2160))
            return Resolution{ 4144, 2176 };
        if (resolutionMatches(requested, 4056, 3040))
            return Resolution{ 3792, 2824 };
        if (isImx585LowResolutionAlias(requested) ||
            resolutionMatches(requested, 2028, 1080) ||
            resolutionMatches(requested, 2028, 1520))
            return Resolution{ 4144, 2176 };
        return Resolution{ 4144, 2176 };
    case SensorFamily::Imx283:
        // The bit depth is not known here: a mode of either depth and the generic full HD / UHD aliases
        // stay as they are (normalizedImx283ResolutionForBitDepth settles them once the depth is).
        if (isImx283Resolution(requested) || imx283::isGenericAlias(requested.width, requested.height))
            return requested;
        return normalizedImx283ResolutionForBitDepth(requested, 12);
    case SensorFamily::Imx477:
        return normalizedImx477Resolution(requested);
    case SensorFamily::Imx577:
        if (requested.width == 1332 && requested.height == 990)
            return requested;
        if ((requested.width == 2028 && requested.height == 1080) ||
            isImx585LowResolutionAlias(requested))
            return Resolution{ 2028, 1080 };
        if (requested.width == 2028 && requested.height == 1520)
            return requested;
        if ((requested.width == 4056 && requested.height == 2160) ||
            isImx585HighResolutionAlias(requested))
            return Resolution{ 4056, 2160 };
        if (requested.width == 4056 && requested.height == 3040)
            return requested;
        return Resolution{ 2028, 1080 };
    case SensorFamily::Imx585:
        if (const auto *mode = imx585ModeForResolution(
                apertar::imx585::classFor(normalizeRawBitDepth(rawBitDepth), clearHdr), requested))
            return Resolution{ mode->width, mode->height };
        return Resolution{ 1920, 1080 };
    case SensorFamily::Unknown:
        return requested;
    }

    return requested;
}

bool isFourKCaptureResolution(SensorFamily sensorFamily, Resolution requested, uint32_t rawBitDepth = 12,
                              bool clearHdr = false)
{
    const Resolution resolution = sensorFamily == SensorFamily::Unknown
        ? requested
        : normalizedResolutionForSensor(sensorFamily, requested, rawBitDepth, clearHdr);

    switch (sensorFamily) {
    case SensorFamily::Imx477:
    case SensorFamily::Imx577:
        return resolution.width == 4056;
    case SensorFamily::Imx585:
        return resolution.width == 3840;
    case SensorFamily::Imx294:
        return resolution.width >= 3392;
    case SensorFamily::Imx283:
        return resolution.width >= 3840;
    case SensorFamily::Unknown:
        return resolution.width >= 3840;
    }

    return false;
}

bool isApproximatelyFourThree(Resolution resolution)
{
    const int64_t widthTerm = static_cast<int64_t>(resolution.width) * 3;
    const int64_t heightTerm = static_cast<int64_t>(resolution.height) * 4;
    const int64_t tolerance = std::max<int64_t>(8, std::max(widthTerm, heightTerm) / 50);
    return std::abs(widthTerm - heightTerm) <= tolerance;
}

bool isLosslessFourKCapture(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    return settings.recordingFormat == RecordingFormat::Cdng &&
           settings.cdngCompression == CdngCompression::LosslessJpeg &&
           isFourKCaptureResolution(sensorFamily, settings.resolution, settings.rawBitDepth, settings.clearHdr);
}

bool isLosslessTwoKCapture(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    const Resolution resolution = sensorFamily == SensorFamily::Unknown
        ? settings.resolution
        : normalizedResolutionForSensor(sensorFamily, settings.resolution);
    return settings.recordingFormat == RecordingFormat::Cdng &&
           settings.cdngCompression == CdngCompression::LosslessJpeg &&
           resolution.width == 2028;
}

// The ISO that keeps the sensor on the gain code it is measured at. The gain-to-code step rounds
// down (0.3 dB per code), so ISO 794 for a measured 7.94x lands one code lower; rounding up keeps it.
#if APERTARCORE_HAS_LIBCAMERA
// Sample rate from a WAV's fmt chunk (Core's WAVs carry a bext chunk first); 0 if unreadable.
uint32_t wavSampleRate(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    char riff[12] = {};
    if (!input.read(riff, sizeof(riff)) || std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0)
        return 0;
    char header[8] = {};
    while (input.read(header, sizeof(header))) {
        uint32_t size = 0;
        std::memcpy(&size, header + 4, sizeof(size));
        if (std::memcmp(header, "fmt ", 4) == 0) {
            char fmt[8] = {};
            if (size < 8 || !input.read(fmt, sizeof(fmt)))
                return 0;
            uint32_t rate = 0;
            std::memcpy(&rate, fmt + 4, sizeof(rate));
            return rate;
        }
        input.seekg(static_cast<std::streamoff>(size + (size & 1u)), std::ios::cur);
    }
    return 0;
}

std::string shellQuote(const std::string &text)
{
    std::string quoted = "'";
    for (char ch : text)
        quoted += ch == '\'' ? std::string("'\\''") : std::string(1, ch);
    return quoted + "'";
}
#endif

uint32_t isoForMeasuredGain(float gain)
{
    return static_cast<uint32_t>(std::clamp(static_cast<long>(std::ceil(gain * 100.0f)), 50l, 51200l));
}

// [camera] in apertar-hardware.conf: the highest ISO each Clear HDR mode may use, 0 = no cap.
// 12-bit: the sensor merges HG and LG only while GAIN + EXP_GAIN <= 29.1 dB, so with the driver's
// +12 dB EXP_GAIN up to gain code 57 (17.1 dB), ISO 720. 16-bit: the driver caps Clear HDR gain at
// code 80 (24 dB), ISO 1585; above it only the preview brightens (ISP digital gain), not the file.
struct CameraSection {
    uint32_t max12 = 720;
    uint32_t max16 = 1585;
};

CameraSection loadCameraSection()
{
    CameraSection limits;
    std::vector<std::filesystem::path> candidates;
    if (const char *envPath = std::getenv("APERTAR_HARDWARE_CONFIG"); envPath && *envPath)
        candidates.emplace_back(envPath);
    candidates.emplace_back("/home/pi/apertar-hardware.conf");
    candidates.emplace_back("/boot/firmware/apertar-hardware.conf");
    candidates.emplace_back("/boot/apertar-hardware.conf");
    for (const auto &path : candidates) {
        std::ifstream input(path);
        if (!input.is_open())
            continue;
        bool inCamera = false;
        std::string line;
        while (std::getline(input, line)) {
            if (const auto comment = line.find_first_of("#;"); comment != std::string::npos)
                line.erase(comment);
            line.erase(std::remove_if(line.begin(), line.end(),
                                      [](unsigned char ch) { return std::isspace(ch); }), line.end());
            if (line.empty())
                continue;
            if (line.front() == '[' && line.back() == ']') {
                inCamera = line == "[camera]";
                continue;
            }
            const auto eq = line.find('=');
            if (!inCamera || eq == std::string::npos)
                continue;
            char *end = nullptr;
            const std::string key = line.substr(0, eq);
            const long value = std::strtol(line.c_str() + eq + 1, &end, 10);
            if (!end || *end != '\0' || value < 0 || value > 51200)
                continue;
            if (key == "clear_hdr_iso_max_12bit")
                limits.max12 = static_cast<uint32_t>(value);
            else if (key == "clear_hdr_iso_max_16bit")
                limits.max16 = static_cast<uint32_t>(value);
        }
        break; // the first file found is the config, as for the hardware sections
    }
    return limits;
}

#if APERTARCORE_HAS_LIBCAMERA
// The write-buffer keys of [storage], read from the hardware file at the start of each take, so a save in the
// Config pane applies to the next take. Bad or missing keys are unset (see bufferbudget::bufferConfProblem).
bufferbudget::BufferConf loadBufferConf()
{
    std::vector<std::filesystem::path> candidates;
    if (const char *envPath = std::getenv("APERTAR_HARDWARE_CONFIG"); envPath && *envPath)
        candidates.emplace_back(envPath);
    candidates.emplace_back("/home/pi/apertar-hardware.conf");
    candidates.emplace_back("/boot/firmware/apertar-hardware.conf");
    candidates.emplace_back("/boot/apertar-hardware.conf");
    for (const auto &path : candidates) {
        std::ifstream input(path);
        if (!input.is_open())
            continue;
        std::ostringstream text;
        text << input.rdbuf();
        return bufferbudget::parseBufferConf(text.str());
    }
    return {};
}
#endif

// Read once: a change in the file takes effect at the next Core start.
const CameraSection &cameraSection()
{
    static const CameraSection limits = loadCameraSection();
    return limits;
}

// The ISO cap of the Clear HDR mode in use, 0 = none (or Clear HDR off).
uint32_t clearHdrIsoCap(const CaptureSettings &settings)
{
    if (!settings.clearHdr)
        return 0;
    const CameraSection &limits = cameraSection();
    return normalizeRawBitDepth(settings.rawBitDepth) == 16 ? limits.max16 : limits.max12;
}

// Patrik's rule (2026-10-28, after the temp build): Clear HDR records uncompressed cDNG and SDR
// lossless, however the mode is switched. Lossless overflows the write queue in Clear HDR 16-bit
// (19 drops in 6.5 s at 24 fps). Called wherever clearHdr changes, with the previous value.
void applyClearHdrCompression(CaptureSettings &next, bool wasClearHdr)
{
    if (next.recordingFormat == RecordingFormat::Cdng && next.clearHdr != wasClearHdr)
        next.cdngCompression = next.clearHdr ? CdngCompression::Uncompressed : CdngCompression::LosslessJpeg;
}

// The format word of a recording format as the ladder texts name it (ladder::kFormatWords).
std::string formatWordFor(RecordingFormat format, CdngCompression compression, LossyDngRatio ratio, ProresProfile profile)
{
    switch (format) {
    case RecordingFormat::Cdng: return compression == CdngCompression::LosslessJpeg ? "lossless_jpeg" : "none";
    case RecordingFormat::LossyDng: return ratio == LossyDngRatio::R5 ? "lossy_5to1" : "lossy_3to1";
    case RecordingFormat::Mlv: return "mlv";
    case RecordingFormat::H264: return "h264";
    case RecordingFormat::Prores:
        return profile == ProresProfile::HQ ? "prores_hq" : profile == ProresProfile::LT ? "prores_lt"
             : profile == ProresProfile::Proxy ? "prores_proxy" : "prores";
    }
    return "none";
}

std::string formatWordOf(const CaptureSettings &settings)
{
    return formatWordFor(settings.recordingFormat, settings.cdngCompression, settings.lossyDngRatio, settings.proresProfile);
}

// The recording format a format word names.
RecordingFormat recordingFormatOfWord(const std::string &word)
{
    if (word == "lossy_3to1" || word == "lossy_5to1") return RecordingFormat::LossyDng;
    if (word == "mlv") return RecordingFormat::Mlv;
    if (word == "h264") return RecordingFormat::H264;
    if (word.rfind("prores", 0) == 0) return RecordingFormat::Prores;
    return RecordingFormat::Cdng;
}

// The format an auto step records in: Lossy DNG, MLV, ProRes (the Record profile) and H.264 as the Record format has
// them; cDNG takes the table's compression (tableCompression, the step's own cell or the default for its class).
std::string autoFormatWord(const CaptureSettings &settings, const ladder::Rung &rung)
{
    const CaptureSettings::RecordFormatChoice record = recordChoiceOf(settings);
    if (record.format == RecordingFormat::Cdng)
        return ladder::effectiveCompression(rung);
    return formatWordFor(record.format, CdngCompression::Uncompressed, record.lossyDngRatio, record.proresProfile);
}

// What a step records in: its own format, else the Record format's.
std::string stepFormatWord(const CaptureSettings &settings, const ladder::Rung &rung)
{
    return rung.formatSet.empty() ? autoFormatWord(settings, rung) : rung.formatSet;
}

// The word of the Record format for the reply: cdng, lossy_dng, mlv, prores or h264, and its label.
std::string recordFormatName(const CaptureSettings &settings)
{
    switch (recordChoiceOf(settings).format) {
    case RecordingFormat::Cdng: return "cdng";
    case RecordingFormat::LossyDng: return "lossy_dng";
    case RecordingFormat::Mlv: return "mlv";
    case RecordingFormat::H264: return "h264";
    case RecordingFormat::Prores: return "prores";
    }
    return "cdng";
}

std::string recordFormatLabel(const CaptureSettings &settings)
{
    const CaptureSettings::RecordFormatChoice record = recordChoiceOf(settings);
    if (record.format == RecordingFormat::Cdng)
        return "cDNG";
    return ladder::formatLabel(formatWordFor(record.format, CdngCompression::Uncompressed, record.lossyDngRatio, record.proresProfile));
}

// Puts a step's format word into the running fields.
void setFormatByWord(CaptureSettings &settings, const std::string &word)
{
    settings.recordingFormat = recordingFormatOfWord(word);
    if (word == "none" || word == "lossless_jpeg")
        settings.cdngCompression = word == "none" ? CdngCompression::Uncompressed : CdngCompression::LosslessJpeg;
    else if (word == "lossy_3to1" || word == "lossy_5to1")
        settings.lossyDngRatio = word == "lossy_5to1" ? LossyDngRatio::R5 : LossyDngRatio::R3;
    else if (word.rfind("prores", 0) == 0)
        settings.proresProfile = word == "prores_hq" ? ProresProfile::HQ : word == "prores_lt" ? ProresProfile::LT
            : word == "prores_proxy" ? ProresProfile::Proxy : ProresProfile::Standard;
}

// Applies a step's format. Its own, else the Record format's (cDNG: the table's compression). The Record format is
// kept in recordChoice while the step runs another one, so the next auto step, a restart and the saved profiles
// still see the operator's format.
void applyRungFormat(CaptureSettings &settings, const ladder::Rung &rung)
{
    const CaptureSettings::RecordFormatChoice record = recordChoiceOf(settings);
    setFormatByWord(settings, stepFormatWord(settings, rung));
    const bool same = settings.recordingFormat == record.format &&
        (record.format != RecordingFormat::LossyDng || settings.lossyDngRatio == record.lossyDngRatio) &&
        (record.format != RecordingFormat::Prores || settings.proresProfile == record.proresProfile);
    if (same)
        settings.recordChoice.reset();
    else
        settings.recordChoice = record;
}

// The raw format in use, for the running line.
std::string compressionLabel(const CaptureSettings &settings)
{
    if (settings.recordingFormat == RecordingFormat::LossyDng)
        return settings.lossyDngRatio == LossyDngRatio::R5 ? "Lossy 5:1" : "Lossy 3:1";
    if (settings.recordingFormat == RecordingFormat::Mlv)
        return "MLV";
    if (settings.recordingFormat == RecordingFormat::Prores || settings.recordingFormat == RecordingFormat::H264)
        return ladder::formatLabel(formatWordOf(settings));
    return settings.cdngCompression == CdngCompression::LosslessJpeg ? "Lossless JPEG" : "Uncompressed";
}

// The table's name for the raw format in use; null for MLV (the table has no rows for it: the mode's suggestion
// stands) and for ProRes and H.264 (no table).
const char *tableCompression(const CaptureSettings &settings)
{
    if (settings.recordingFormat == RecordingFormat::LossyDng)
        return settings.lossyDngRatio == LossyDngRatio::R5 ? "lossy_5to1" : "lossy_3to1";
    if (settings.recordingFormat == RecordingFormat::Mlv)
        return nullptr;
    return settings.cdngCompression == CdngCompression::LosslessJpeg ? "lossless_jpeg" : "none";
}

// The limits table has rows for the raw formats; MLV takes the mode's suggestion. ProRes and H.264 have none: a step
// in them serves up to the sensor's ceiling in that format.
bool tableCoversFormat(const std::string &word)
{
    return !ladder::isProcessedFormatWord(word);
}

// A step is the running one when its mode and its format are the running ones. An auto step in cDNG or Lossy DNG
// matches either: the table's compression may have moved under it (a lever), and the next apply puts it right.
bool candidateFormatIsRunning(const ladder::Candidate &c, const CaptureSettings &s)
{
    if (!c.mode.formatSet.empty())
        return c.format == formatWordOf(s);
    const auto raw = [](RecordingFormat f) { return f == RecordingFormat::Cdng || f == RecordingFormat::LossyDng; };
    const RecordingFormat want = recordingFormatOfWord(c.format);
    if (raw(s.recordingFormat) && raw(want))
        return true;
    return s.recordingFormat == want && (want != RecordingFormat::Prores || c.format == formatWordOf(s));
}

bool candidateIsRunning(const ladder::Candidate &c, const CaptureSettings &s)
{
    return c.mode.width == s.resolution.width && c.mode.height == s.resolution.height && c.mode.bits == s.rawBitDepth &&
        c.mode.clearHdr == s.clearHdr && candidateFormatIsRunning(c, s);
}

// Whether moving from one settings to the other needs the pipeline restarted: another mode, preview denoise tuning,
// Log, recording format or ProRes profile. A change of the raw compression alone does not.
bool modeRestartNeeded(const CaptureSettings &a, const CaptureSettings &b)
{
    return a.resolution.width != b.resolution.width || a.resolution.height != b.resolution.height ||
        a.rawBitDepth != b.rawBitDepth || a.clearHdr != b.clearHdr || a.previewTdn != b.previewTdn || a.cdngLog != b.cdngLog ||
        a.recordingFormat != b.recordingFormat || (a.recordingFormat == RecordingFormat::Prores && a.proresProfile != b.proresProfile);
}

// The ladder owns the compression only while the Record format is cDNG or Lossy DNG.
bool recordIsRawDng(const CaptureSettings &settings)
{
    const RecordingFormat record = recordChoiceOf(settings).format;
    return record == RecordingFormat::Cdng || record == RecordingFormat::LossyDng;
}

constexpr const char *kLadderOwnsCompression =
    "Dynamic resolution sets the compression for each resolution. Pick a resolution by hand, or turn "
    "Dynamic resolution off (Settings > Modes > Dynamic resolution), to choose it.";

// Clear HDR runs without auto ISO and auto WB (the ISP statistics are not valid in the 16-bit mode,
// and Patrik's rule keeps both depths alike) and with its ISO cap. Whatever turns Clear HDR on keeps
// the values in use and remembers to give auto back in SDR, so every path (setters, presets, a
// settings file from before this rule) ends up the same.
void enforceClearHdrExposureRules(CaptureSettings &settings)
{
    if (settings.clearHdr) {
        if (settings.isoAuto) {
            settings.isoAuto = false;
            settings.isoAutoAfterClearHdr = true;
        }
        if (settings.whiteBalanceAuto) {
            settings.whiteBalanceAuto = false;
            settings.whiteBalanceAutoAfterClearHdr = true;
        }
        if (const uint32_t cap = clearHdrIsoCap(settings); cap > 0)
            settings.iso = std::min(settings.iso, cap);
        return;
    }
    if (settings.isoAutoAfterClearHdr) {
        settings.isoAuto = true;
        settings.isoAutoAfterClearHdr = false;
    }
    if (settings.whiteBalanceAutoAfterClearHdr) {
        settings.whiteBalanceAuto = true;
        settings.whiteBalanceAutoAfterClearHdr = false;
    }
}

// Lossless JPEG slows down as noise grows, so ISO is capped; 1600 on Patrik's request
// (temp 753f181, 2026-10-27: 12-bit lossless 4K25 had queue headroom, C0013 peak 2/24).
constexpr uint32_t kLosslessMaxIso = 1600;

// Whether the lossless cDNG limits (ISO, manual ISO, FPS) apply to these settings.
bool losslessCaptureLimited(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    if (settings.photoModeEnabled || sensorFamily == SensorFamily::Imx294)
        return false;
    const bool imx585 = sensorFamily == SensorFamily::Imx585 &&
                        settings.recordingFormat == RecordingFormat::Cdng &&
                        settings.cdngCompression == CdngCompression::LosslessJpeg;
    return imx585 || isLosslessFourKCapture(settings, sensorFamily) || isLosslessTwoKCapture(settings, sensorFamily);
}

double modeMaximumFps(const CaptureSettings &settings, SensorFamily sensorFamily);

// APERTAR_LOSSLESS_FPS_LIMIT=<n> (read once): n > 0 caps the IMX585 lossless cDNG fps at min(n, mode max);
// =30 is the old fixed cap. Unset: the IMX585 lossless ceiling is the mode's own maximum.
std::optional<double> losslessFpsOverride()
{
    static const std::optional<double> limit = [] {
        const char *value = std::getenv("APERTAR_LOSSLESS_FPS_LIMIT");
        const auto parsed = fpsceiling::parseLosslessFpsLimit(value);
        if (parsed)
            std::cerr << "ApertarCore lossless fps limit: APERTAR_LOSSLESS_FPS_LIMIT=" << *parsed
                      << " (IMX585 lossless cDNG, within the sensor mode's maximum)\n";
        else if (value && *value)
            std::cerr << "ApertarCore lossless fps limit: ignoring APERTAR_LOSSLESS_FPS_LIMIT=" << value << "\n";
        return parsed;
    }();
    return limit;
}

// The lossless cDNG FPS limit; 0 when the lossless limits do not apply. The IMX585's is the mode's maximum
// (the measured lossless encoder capacity at 4K 12-bit is ~69 fps, so 30 was a policy, not a limit).
double losslessMaximumFps(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    if (!losslessCaptureLimited(settings, sensorFamily))
        return 0.0;
    const bool imx585 = sensorFamily == SensorFamily::Imx585 &&
                        settings.recordingFormat == RecordingFormat::Cdng &&
                        settings.cdngCompression == CdngCompression::LosslessJpeg;
    return imx585 ? fpsceiling::losslessImx585Fps(modeMaximumFps(settings, sensorFamily), losslessFpsOverride())
        : (isLosslessTwoKCapture(settings, sensorFamily) ? 60.0
        : (isApproximatelyFourThree(settings.resolution) ? 24.0 : 30.0));
}

void enforceLosslessCaptureLimits(CaptureSettings &settings, SensorFamily sensorFamily)
{
    if (!losslessCaptureLimited(settings, sensorFamily))
        return;

    settings.iso = std::min(settings.iso, kLosslessMaxIso);
    // Upstream keeps lossless on manual ISO, so the AGC cannot pass the cap. On the IMX585 the
    // AGC already stops at gain 8 (ISO 800, the default tuning's normal exposure mode, channel
    // 0), below the cap, so auto ISO stays (Patrik, 2026-10-28). Other sensors are unchecked.
    if (sensorFamily != SensorFamily::Imx585)
        settings.isoAuto = false;
    settings.fps = std::min(settings.fps, losslessMaximumFps(settings, sensorFamily));
}

// The highest ISO the current mode takes, 0 = none; published as iso_max so the UIs cut
// their ISO lists where the sanitiser caps (Clear HDR above, lossless here).
uint32_t maximumIsoForSettings(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    uint32_t cap = clearHdrIsoCap(settings);
    if (losslessCaptureLimited(settings, sensorFamily))
        cap = cap > 0 ? std::min(cap, kLosslessMaxIso) : kLosslessMaxIso;
    return cap;
}

double imx477MaximumSupportedFpsForResolution(Resolution resolution, uint32_t rawBitDepth)
{
    const uint32_t bitDepth = normalizeRawBitDepth(rawBitDepth);

    if (resolution.width == 1332 && resolution.height == 990) {
        if (bitDepth == 8)
            return 282.17;
        if (bitDepth == 10)
            return 233.92;
        return 136.43;
    }

    if (resolution.width == 2028) {
        switch (resolution.height) {
        case 796:
            return bitDepth == 8 ? 242.48 : (bitDepth == 10 ? 198.85 : 167.79);
        case 812:
            return bitDepth == 8 ? 237.98 : (bitDepth == 10 ? 195.12 : 164.66);
        case 848:
            return bitDepth == 8 ? 228.41 : (bitDepth == 10 ? 187.30 : 158.05);
        case 864:
            return bitDepth == 8 ? 224.42 : (bitDepth == 10 ? 183.99 : 155.28);
        case 914:
            return bitDepth == 8 ? 212.72 : (bitDepth == 10 ? 174.43 : 147.21);
        case 922:
            return bitDepth == 8 ? 210.97 : (bitDepth == 10 ? 173.01 : 145.99);
        case 1014:
            return bitDepth == 8 ? 192.72 : (bitDepth == 10 ? 158.00 : 133.35);
        case 1068:
            return bitDepth == 8 ? 183.39 : (bitDepth == 10 ? 150.38 : 126.89);
        case 1080:
            return bitDepth == 8 ? 181.42 : (bitDepth == 10 ? 148.77 : 125.55);
        case 1096:
            return bitDepth == 8 ? 178.89 : (bitDepth == 10 ? 146.69 : 123.79);
        case 1140:
            return bitDepth == 8 ? 172.27 : (bitDepth == 10 ? 141.26 : 119.20);
        case 1520:
            return bitDepth == 8 ? 130.51 : (bitDepth == 10 ? 107.02 : 90.31);
        default:
            break;
        }
    }

    if (resolution.width == 4056) {
        switch (resolution.height) {
        case 1592:
            return bitDepth == 8 ? 66.44 : (bitDepth == 10 ? 53.84 : 45.26);
        case 1624:
            return bitDepth == 8 ? 65.16 : (bitDepth == 10 ? 52.81 : 44.40);
        case 1696:
            return bitDepth == 8 ? 62.47 : (bitDepth == 10 ? 50.63 : 42.56);
        case 1728:
            return bitDepth == 8 ? 61.35 : (bitDepth == 10 ? 50.00 : 41.80);
        case 1828:
            return bitDepth == 8 ? 58.08 : (bitDepth == 10 ? 47.07 : 39.57);
        case 1844:
            return bitDepth == 8 ? 57.59 : (bitDepth == 10 ? 46.67 : 39.24);
        case 2028:
            return bitDepth == 8 ? 52.48 : (bitDepth == 10 ? 42.54 : 35.76);
        case 2136:
            return bitDepth == 8 ? 49.89 : (bitDepth == 10 ? 40.43 : 33.99);
        case 2160:
            return bitDepth == 8 ? 49.34 : (bitDepth == 10 ? 40.00 : 33.62);
        case 2192:
            return bitDepth == 8 ? 48.64 : (bitDepth == 10 ? 39.42 : 33.14);
        case 2280:
            return bitDepth == 8 ? 46.80 : (bitDepth == 10 ? 37.93 : 31.89);
        case 3040:
            return bitDepth == 8 ? 35.28 : (bitDepth == 10 ? 28.60 : 24.04);
        default:
            break;
        }
    }

    return 120.0;
}

double imx477MaximumUncompressedCdngFpsForResolution(Resolution resolution, uint32_t rawBitDepth)
{
    const uint32_t bitDepth = normalizeRawBitDepth(rawBitDepth);

    if (resolution.width == 2028) {
        switch (resolution.height) {
        case 796:
            return bitDepth == 8 ? 140.0 : 120.0;
        case 812:
            return bitDepth == 8 ? 140.0 : 120.0;
        case 848:
            return bitDepth == 8 ? 140.0 : 120.0;
        case 864:
            return 120.0;
        case 914:
            return bitDepth == 10 ? 130.0 : 120.0;
        case 922:
            return bitDepth == 10 ? 130.0 : 120.0;
        case 1014:
            return 100.0;
        case 1068:
            return 100.0;
        case 1080:
            return 100.0;
        case 1096:
            return 90.0;
        case 1140:
            return bitDepth == 12 ? 60.0 : 90.0;
        case 1520:
            return bitDepth == 12 ? 60.0 : 90.0;
        default:
            break;
        }
    }

    if (resolution.width == 4056) {
        switch (resolution.height) {
        case 1592:
        case 1624:
        case 1696:
        case 1728:
        case 1828:
        case 1844:
        case 2028:
        case 2136:
        case 2160:
        case 2192:
        case 2280:
            return 30.0;
        case 3040:
            return bitDepth == 8 ? 25.0 : (bitDepth == 10 ? 24.0 : 24.0);
        default:
            break;
        }
    }

    return 1000.0;
}

std::optional<double> probedMaximumFps(Resolution sensorSize, uint32_t bitDepth, bool clearHdr)
{
    std::lock_guard<std::mutex> lock(probedSensorModesMutex);
    for (const auto &mode : probedSensorModes) {
        if (mode.clearHdr == clearHdr && mode.bitDepth == bitDepth && mode.maxFps > 0 &&
            resolutionMatches(mode.size, sensorSize.width, sensorSize.height))
            return mode.maxFps;
    }
    return std::nullopt;
}

// Core's own ceiling per mode. sensorLimitKnown: the probe supplies the sensor's real
// limit, so the ceiling no longer has to be safe at every link frequency.
double tableMaximumFpsForResolution(SensorFamily sensorFamily, Resolution requested, uint32_t rawBitDepth,
                                    bool clearHdr, bool sensorLimitKnown)
{
    const Resolution normalized = normalizedResolutionForSensor(sensorFamily, requested, rawBitDepth, clearHdr);

    switch (sensorFamily) {
    case SensorFamily::Imx283: {
        // The driver's floor with crop_vmax=0 for the active size at this bit depth.
        const uint32_t bits = normalizeRawBitDepth(rawBitDepth) == 10 ? 10u : 12u;
        const Resolution active = normalizedImx283ResolutionForBitDepth(requested, bits);
        if (const double floor = imx283::floorFps(bits, active.width, active.height); floor > 0.0)
            return floor;
        break;
    }
    case SensorFamily::Imx294:
        if (normalized.width == 3792 && normalized.height == 2824)
            return 34.70;
        if ((normalized.width == 3792 && normalized.height == 2528) ||
            (normalized.width == 3392 && normalized.height == 2824))
            return 34.70;
        if (normalized.width == 4176 && normalized.height == 2176)
            return 40.95;
        if ((normalized.width == 4096 && normalized.height == 2048) ||
            (normalized.width == 4096 && normalized.height == 1844) ||
            (normalized.width == 4096 && normalized.height == 1744) ||
            (normalized.width == 4096 && normalized.height == 1716) ||
            (normalized.width == 4096 && normalized.height == 1640) ||
            (normalized.width == 2048 && normalized.height == 1080) ||
            (normalized.width == 1920 && normalized.height == 1080))
            return 40.95;
        if (normalized.width == 3872 && normalized.height == 2176)
            return normalizeRawBitDepth(rawBitDepth) == 10 ? 41.08 : 40.95;
        if (normalized.width == 4144 && normalized.height == 2176)
            return 41.08;
        break;
    case SensorFamily::Imx477:
        return imx477MaximumSupportedFpsForResolution(normalized, rawBitDepth);
    case SensorFamily::Imx577:
        if (normalized.width == 1332 && normalized.height == 990)
            return 101.68;
        if (normalized.width == 2028 && normalized.height == 1080)
            return 62.81;
        if (normalized.width == 2028 && normalized.height == 1520)
            return 45.19;
        if (normalized.width == 4056 && normalized.height == 2160)
            return 16.39;
        if (normalized.width == 4056 && normalized.height == 3040)
            return 11.72;
        break;
    case SensorFamily::Imx585:
        // The sensor rows are 2160 tall in every full-height mode (all the 4K-height windows, 4K itself):
        // Clear HDR doubles VMAX, 30 fps at link 891 MHz, 25 at the driver's default 720 MHz.
        if (normalized.height == 2160)
            return clearHdr && !sensorLimitKnown ? 25.0 : 30.0;
        return 60.0;
    case SensorFamily::Unknown:
        break;
    }

    return 120.0;
}

// APERTAR_FPS_LIMIT=probe: the fps ceiling is the probe alone. Unset (or "table"), it is min(table, probe).
bool fpsLimitProbeOnly()
{
    const char *value = std::getenv("APERTAR_FPS_LIMIT");
    return value && std::string(value) == "probe";
}

// The sensor's maximum fps for the mode: the lower of Core's table and the startup probe, the table alone
// when the probe has no value.
double maximumSupportedFpsForResolution(SensorFamily sensorFamily, Resolution requested, uint32_t rawBitDepth = 12,
                                        bool clearHdr = false)
{
    const SensorModeSelection mode = sensorModeForRequestedResolution(sensorFamily, requested, rawBitDepth);
    const auto probed = probedMaximumFps(mode.rawResolution, mode.bitDepth, clearHdr);
    const double table = tableMaximumFpsForResolution(sensorFamily, requested, rawBitDepth, clearHdr, probed.has_value());
    if (!probed)
        return table;
    // The IMX283 stays at min(probe, the driver's floor): the probe can report more than it delivers.
    return fpsLimitProbeOnly() && sensorFamily != SensorFamily::Imx283 ? *probed : std::min(table, *probed);
}

uint32_t supportedRawBitDepthForSensor(SensorFamily sensorFamily, uint32_t requestedBitDepth, bool clearHdr)
{
    const uint32_t bitDepth = normalizeRawBitDepth(requestedBitDepth);

    switch (sensorFamily) {
    case SensorFamily::Imx477:
    case SensorFamily::Imx577:
        if (bitDepth == 8 || bitDepth == 10 || bitDepth == 12)
            return bitDepth;
        break;
    case SensorFamily::Imx294:
    case SensorFamily::Imx283:
        if (bitDepth == 10 || bitDepth == 12)
            return bitDepth;
        break;
    case SensorFamily::Imx585:
        if (clearHdr)                       // Clear HDR has a 12-bit and a 16-bit sensor mode only
            return bitDepth == 16 ? 16u : 12u;
        if (bitDepth == 10 || bitDepth == 12)
            return bitDepth;
        break;
    case SensorFamily::Unknown:
        return bitDepth;
    }

    return 12u;
}

// The current mode's FPS ceiling before the lossless limit: the sensor table or probe, and the
// IMX477 uncompressed cDNG limit.
double modeMaximumFps(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    double maxFps = maximumSupportedFpsForResolution(sensorFamily, settings.resolution, settings.rawBitDepth,
                                                     settings.clearHdr);
    if (!settings.photoModeEnabled && sensorFamily == SensorFamily::Imx477 &&
        settings.recordingFormat == RecordingFormat::Cdng &&
        settings.cdngCompression == CdngCompression::Uncompressed) {
        maxFps = std::min(
            maxFps,
            imx477MaximumUncompressedCdngFpsForResolution(settings.resolution, settings.rawBitDepth));
    }
    return maxFps;
}

// The storage pre-roll's target: the highest fps the SENSOR delivers for the running mode (resolution, bit depth, Clear
// HDR: the lower of the table and the startup probe). Not applied: the lossless-JPEG cap, the mode ladder's caps
// from the table of known limits, the speed-ramp limits and the IMX477 uncompressed-cDNG table (modeMaximumFps has the
// last one).
double prerollMaximumFps(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    return maximumSupportedFpsForResolution(sensorFamily, settings.resolution, settings.rawBitDepth, settings.clearHdr);
}

// The highest FPS the current mode takes; published as fps_max so the UIs cut their FPS
// lists where the sanitiser clamps.
double maximumFpsForSettings(const CaptureSettings &settings, SensorFamily sensorFamily)
{
    const double lossless = losslessMaximumFps(settings, sensorFamily);
    const double mode = modeMaximumFps(settings, sensorFamily);
    return lossless > 0.0 ? std::min(mode, lossless) : mode;
}

CaptureSettings sanitizeSettingsForSensor(CaptureSettings settings, SensorFamily sensorFamily,
                                          bool monochromeSensor = false)
{
    settings = supportedRecordingSettings(settings);
    settings = clampCaptureSettings(settings);
    if (!settings.photoModeEnabled && isProcessedVideoFormat(settings.recordingFormat)) {
        settings.resolution = processedVideoCaptureResolutionForSensor(settings, sensorFamily);
    }
    // ProRes and H.264 read the sensor at 10 bits; in Clear HDR at 16, the Clear HDR mode with binned 1920x1080.
    if (!settings.photoModeEnabled && isProcessedVideoFormat(settings.recordingFormat))
        settings.rawBitDepth = settings.clearHdr ? 16u : 10u;

    if (sensorFamily == SensorFamily::Unknown) {
        enforceLosslessCaptureLimits(settings, sensorFamily);
        return settings;
    }

    if (sensorFamily != SensorFamily::Imx585)
        settings.clearHdr = false;      // Clear HDR is an IMX585 feature
    if (!settings.photoModeEnabled && isProcessedVideoFormat(settings.recordingFormat))
        settings.rawBitDepth = settings.clearHdr ? 16u : 10u;
    else
        settings.rawBitDepth = supportedRawBitDepthForSensor(sensorFamily, settings.rawBitDepth, settings.clearHdr);
    // The mono driver offers Clear HDR only at 3840x2160 (12-bit with ccmp, 16-bit as 3840x2200 transport).
    if (sensorFamily == SensorFamily::Imx585 && monochromeSensor && settings.clearHdr)
        settings.resolution = Resolution{ 3840, 2160 };
    // The IMX585 size is a row of the class (bit depth, Clear HDR): a size the class lacks takes its nearest row.
    settings.resolution = normalizedResolutionForSensor(sensorFamily, settings.resolution,
                                                        settings.rawBitDepth, settings.clearHdr);
    enforceClearHdrExposureRules(settings);

    if (sensorFamily == SensorFamily::Imx294)
        settings.resolution = normalizedImx294ResolutionForBitDepth(settings.resolution, settings.rawBitDepth);
    if (sensorFamily == SensorFamily::Imx283) {
        // ProRes and H.264 read the 2x2 binned readout: the whole sensor at 2.7K, a 12-bit mode (the 10-bit
        // 3840x2160 mode is a 1:1 window in the middle of the sensor). The sensor bit depth is 12; the file's
        // is the codec's (ProRes 10-bit 4:2:2, H.264 8-bit 4:2:0).
        const bool processedVideo = !settings.photoModeEnabled && isProcessedVideoFormat(settings.recordingFormat);
        if (processedVideo)
            settings.rawBitDepth = 12u;
        settings.resolution = normalizedImx283ResolutionForBitDepth(settings.resolution, settings.rawBitDepth);
        // ProRes records the ISP's RGB48 output at the active size: 2736x1824 or one of its crops, the frame kept.
        if (processedVideo) {
            const imx283::Size size = imx283::normalise({ settings.resolution.width, settings.resolution.height }, 12u, 2u);
            settings.resolution = Resolution{ size.width, size.height };
        }
    }

    const double maxFps = modeMaximumFps(settings, sensorFamily);
    if (settings.fps > maxFps)
        settings.fps = maxFps;
    enforceLosslessCaptureLimits(settings, sensorFamily);
    return settings;
}

#if APERTARCORE_HAS_LIBCAMERA
bool parseSizeEnv(const char *value, uint32_t &width, uint32_t &height)
{
    if (!value || !*value)
        return false;

    char *end = nullptr;
    const unsigned long parsedWidth = std::strtoul(value, &end, 10);
    if (!end || (*end != 'x' && *end != 'X'))
        return false;

    const unsigned long parsedHeight = std::strtoul(end + 1, &end, 10);
    if (!end || *end != '\0')
        return false;

    if (parsedWidth < 64 || parsedHeight < 64 || parsedWidth > 7680 || parsedHeight > 4320)
        return false;

    width = static_cast<uint32_t>(parsedWidth) & ~1u;
    height = static_cast<uint32_t>(parsedHeight) & ~1u;
    return width >= 2 && height >= 2;
}

std::pair<uint32_t, uint32_t> h264EncodeBounds(const Resolution &,
                                               const CaptureSettings &settings)
{
    if (settings.recordingFormat == RecordingFormat::Prores)
        return {settings.resolution.width, settings.resolution.height};
    uint32_t width = recordingCapabilities().hardwareH264 ? 1920 : kDefaultH264EncodeWidth;
    uint32_t height = recordingCapabilities().hardwareH264 ? 1080 : kDefaultH264EncodeHeight;
    if (settings.h264Resolution.width > 0 && settings.h264Resolution.height > 0) {
        width = settings.h264Resolution.width;
        height = settings.h264Resolution.height;
    }
    const char *envSizeName = "APERTAR_H264_SIZE";
    const char *envSize = std::getenv(envSizeName);
    if (envSize) {
        uint32_t envWidth = width;
        uint32_t envHeight = height;
        if (parseSizeEnv(envSize, envWidth, envHeight)) {
            if (isSupportedProcessedVideoResolution(settings.recordingFormat, {envWidth, envHeight})) {
                width = envWidth;
                height = envHeight;
            } else {
                std::cerr << "ApertarCore ignoring unsupported " << envSizeName << "="
                          << envSize << "; "
                          << "H.264"
                          << " output resolution is not supported.\n";
            }
        }
    }
    return {width, height};
}

libcamera::Size boundedAspectSize(const Resolution &sensorMode, uint32_t maxWidth, uint32_t maxHeight)
{
    uint32_t width = std::min(maxWidth, sensorMode.width);
    width &= ~1u;
    if (width < 2)
        width = std::min(2u, sensorMode.width);

    uint32_t height = sensorMode.height;
    if (sensorMode.width > 0) {
        const uint64_t scaledHeight = static_cast<uint64_t>(width) * sensorMode.height / sensorMode.width;
        height = static_cast<uint32_t>(std::max<uint64_t>(2, scaledHeight));
    }
    height = std::min(height, std::min(maxHeight, sensorMode.height));
    height &= ~1u;
    if (height < 2)
        height = std::min(2u, sensorMode.height);

    return libcamera::Size(width, height);
}

libcamera::Size previewSizeForSensorMode(const Resolution &sensorMode)
{
    auto size = boundedAspectSize(sensorMode, kPreviewWidth, kPreviewHeight);
    if (sensorMode.width > 0 && sensorMode.height > 0) {
        // Height-limited modes must also shrink in width, not turn a 4:3
        // sensor image into a 16:9 ISP stream that the UI then squeezes.
        const uint64_t widthForHeight = uint64_t(size.height) * sensorMode.width / sensorMode.height;
        size.width = std::min(size.width, static_cast<uint32_t>(widthForHeight)) & ~1u;
        size.width = std::max(2u, size.width);
    }
    return size;
}

libcamera::Size h264EncodeSizeForSensorMode(const Resolution &sensorMode,
                                            const CaptureSettings &settings)
{
    const auto [maxWidth, maxHeight] = h264EncodeBounds(sensorMode, settings);
    if (settings.recordingFormat == RecordingFormat::H264 && recordingCapabilities().hardwareH264)
        return libcamera::Size(maxWidth, maxHeight);
    return boundedAspectSize(sensorMode, maxWidth, maxHeight);
}

bool h264KeepRawStream()
{
    return boolEnvValue("APERTAR_H264_KEEP_RAW_STREAM", false);
}

bool h264SingleYuvStream()
{
    return boolEnvValue("APERTAR_H264_SINGLE_STREAM", false);
}

bool shouldUseRequestedActiveRawCrop(SensorFamily sensorFamily,
                                     const CaptureSettings &settings,
                                     uint32_t configuredWidth,
                                     uint32_t configuredHeight)
{
    const bool imx585Clear16 = sensorFamily == SensorFamily::Imx585 && settings.rawBitDepth == 16;
    if (sensorFamily != SensorFamily::Imx477 && sensorFamily != SensorFamily::Imx577 &&
        sensorFamily != SensorFamily::Imx294 && sensorFamily != SensorFamily::Imx283 && !imx585Clear16)
        return false;
    if (settings.resolution.width == 0 || settings.resolution.height == 0)
        return false;
    if (settings.resolution.width > configuredWidth ||
        (sensorFamily != SensorFamily::Imx294 && sensorFamily != SensorFamily::Imx283 &&
         settings.resolution.width != configuredWidth))
        return false;
    if (settings.resolution.height > configuredHeight)
        return false;
    return settings.resolution.height != configuredHeight || settings.resolution.width != configuredWidth;
}

uint32_t activeRawWidthForConfiguredStream(SensorFamily sensorFamily,
                                          const CaptureSettings &settings,
                                          uint32_t configuredWidth,
                                          uint32_t configuredHeight)
{
    return shouldUseRequestedActiveRawCrop(sensorFamily, settings, configuredWidth, configuredHeight)
        ? settings.resolution.width : configuredWidth;
}

uint32_t activeRawLeftPixelsForConfiguredStream(SensorFamily sensorFamily,
                                               const CaptureSettings &settings,
                                               uint32_t configuredWidth,
                                               uint32_t configuredHeight)
{
    if (shouldUseRequestedActiveRawCrop(sensorFamily, settings, configuredWidth, configuredHeight)) {
        // IMX283: the optical-black columns lead the line, so the active picture is all of them in from the left.
        if (sensorFamily == SensorFamily::Imx283)
            return configuredWidth - settings.resolution.width;
        return ((configuredWidth - settings.resolution.width) / 2u) & ~1u;
    }
    return 0;
}

size_t activeRawLeftBytes(uint32_t pixels, PixelPacking packing,
                          RawBitDepth transportBits, uint8_t unpackedBytes)
{
    if (packing == PixelPacking::PispCompressed1) {
        if (pixels % 8u != 0)
            throw std::runtime_error("RAW crop must align to a PiSP compression block");
        return pixels;
    }
    if (packing == PixelPacking::Unpacked)
        return static_cast<size_t>(pixels) * unpackedBytes;
    const unsigned bits = static_cast<unsigned>(transportBits);
    if ((static_cast<size_t>(pixels) * bits) % 8u != 0)
        throw std::runtime_error("RAW crop must align to a CSI2 packing group");
    return static_cast<size_t>(pixels) * bits / 8u;
}

uint32_t activeRawHeightForConfiguredStream(SensorFamily sensorFamily,
                                            const CaptureSettings &settings,
                                            uint32_t configuredWidth,
                                            uint32_t configuredHeight)
{
    if (shouldUseRequestedActiveRawCrop(sensorFamily, settings, configuredWidth, configuredHeight))
        return settings.resolution.height & ~1u;
    return configuredHeight;
}

uint32_t activeRawTopRowsForConfiguredStream(SensorFamily sensorFamily,
                                             const CaptureSettings &settings,
                                             uint32_t configuredWidth,
                                             uint32_t configuredHeight)
{
    if (shouldUseRequestedActiveRawCrop(sensorFamily, settings, configuredWidth, configuredHeight)) {
        // IMX283: the optical-black rows trail the picture, so it starts at the top.
        if (sensorFamily == SensorFamily::Imx283)
            return 0;
        const uint32_t activeHeight = settings.resolution.height & ~1u;
        return ((configuredHeight - activeHeight) / 2u) & ~1u;
    }
    return 0;
}

size_t activeRawFrameBytes(uint32_t stride, uint32_t activeHeight)
{
    if (stride == 0 || activeHeight == 0)
        return 0;
    return static_cast<size_t>(stride) * static_cast<size_t>(activeHeight);
}

// CPU-cached dma-bufs need a sync before and after the CPU reads them.
bool dmabufCpuSync(int fd, bool begin)
{
    dma_buf_sync sync{};
    sync.flags = DMA_BUF_SYNC_READ | (begin ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END);
    int ret;
    do { ret = ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync); } while (ret < 0 && errno == EINTR);
    if (ret < 0)
        std::cerr << "ApertarCore DMA read sync " << (begin ? "START" : "END")
                  << " failed: " << std::strerror(errno) << "\n";
    return ret == 0;
}

std::array<float, 4> blackLevelsForSensor(SensorFamily sensorFamily)
{
    float blackLevel = 200.0f;
    if (sensorFamily == SensorFamily::Imx477 ||
        sensorFamily == SensorFamily::Imx577)
        blackLevel = 256.0f;
    return { blackLevel, blackLevel, blackLevel, blackLevel };
}

int64_t normalizeFrameDurationToUs(int64_t rawFrameDuration, double fpsHint)
{
    if (rawFrameDuration <= 0)
        return 0;

    const double safeFps = std::max(1.0, fpsHint);
    const int64_t expectedUs = static_cast<int64_t>(1000000.0 / safeFps);
    const int64_t candidateUs = rawFrameDuration;
    const int64_t candidateNsAsUs = rawFrameDuration / 1000;

    // Different libcamera forks have exposed this metadata in either us or ns.
    // Prefer a physically plausible frame duration before comparing proximity:
    // an unsupported requested rate must not make 33,333 us look like 33 us.
    const int64_t minimumPlausibleUs = std::max<int64_t>(1, expectedUs / 8);
    const int64_t maximumPlausibleUs = expectedUs * 8;
    const auto isPlausible = [minimumPlausibleUs, maximumPlausibleUs](int64_t value) {
        return value >= minimumPlausibleUs && value <= maximumPlausibleUs;
    };

    if (isPlausible(candidateUs))
        return candidateUs;
    if (isPlausible(candidateNsAsUs))
        return candidateNsAsUs;

    return candidateUs;
}

std::string readPiSerial()
{
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::string line;
    while (std::getline(cpuinfo, line)) {
        const std::string key = "Serial";
        if (line.rfind(key, 0) != 0)
            continue;
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        std::string serial = line.substr(colon + 1);
        serial.erase(serial.begin(), std::find_if(serial.begin(), serial.end(), [](unsigned char c) {
            return !std::isspace(c);
        }));
        return serial;
    }

    return {};
}

const std::string &cachedPiSerial()
{
    static const std::string serial = readPiSerial();
    return serial;
}

std::string defaultCameraLabel(const std::string &model, const std::string &serial)
{
    if (!serial.empty()) {
        const std::string suffix = serial.size() > 4 ? serial.substr(serial.size() - 4) : serial;
        return model.empty() ? ("CAM-" + suffix) : (model + "-" + suffix);
    }
    return model.empty() ? std::string("Apertar") : model;
}

const std::string &cachedCameraModel()
{
    static const std::string model = "Apertar D1";
    return model;
}

const std::string &cachedCameraLabel()
{
    static const std::string label = defaultCameraLabel(cachedCameraModel(), cachedPiSerial());
    return label;
}

std::string uniqueCameraModelForSensor(SensorFamily sensorFamily, const std::string &sensorModel)
{
    (void)sensorFamily;
    (void)sensorModel;
    return "Blackmagic Micro Cinema Camera";
}

bool formatToRawView(const libcamera::PixelFormat &format,
                     RawBitDepth *bitDepth,
                     PixelPacking *packing,
                     BayerPattern *pattern)
{
    struct FormatInfo {
        libcamera::PixelFormat format;
        RawBitDepth bitDepth;
        PixelPacking packing;
        BayerPattern pattern;
    };

    static const std::array<FormatInfo, 30> kFormats{{
        { libcamera::formats::R8, RawBitDepth::Bits8, PixelPacking::Unpacked, BayerPattern::Monochrome },
        { libcamera::formats::R10, RawBitDepth::Bits10, PixelPacking::Unpacked, BayerPattern::Monochrome },
        { libcamera::formats::R12, RawBitDepth::Bits12, PixelPacking::Unpacked, BayerPattern::Monochrome },
        { libcamera::formats::R16, RawBitDepth::Bits16, PixelPacking::Unpacked, BayerPattern::Monochrome },
        { libcamera::formats::R10_CSI2P, RawBitDepth::Bits10, PixelPacking::Csi2Packed, BayerPattern::Monochrome },
        { libcamera::formats::R12_CSI2P, RawBitDepth::Bits12, PixelPacking::Csi2Packed, BayerPattern::Monochrome },
        { libcamera::formats::SRGGB8, RawBitDepth::Bits8, PixelPacking::Unpacked, BayerPattern::RGGB },
        { libcamera::formats::SGRBG8, RawBitDepth::Bits8, PixelPacking::Unpacked, BayerPattern::GRBG },
        { libcamera::formats::SGBRG8, RawBitDepth::Bits8, PixelPacking::Unpacked, BayerPattern::GBRG },
        { libcamera::formats::SBGGR8, RawBitDepth::Bits8, PixelPacking::Unpacked, BayerPattern::BGGR },
        { libcamera::formats::SRGGB10_CSI2P, RawBitDepth::Bits10, PixelPacking::Csi2Packed, BayerPattern::RGGB },
        { libcamera::formats::SGRBG10_CSI2P, RawBitDepth::Bits10, PixelPacking::Csi2Packed, BayerPattern::GRBG },
        { libcamera::formats::SGBRG10_CSI2P, RawBitDepth::Bits10, PixelPacking::Csi2Packed, BayerPattern::GBRG },
        { libcamera::formats::SBGGR10_CSI2P, RawBitDepth::Bits10, PixelPacking::Csi2Packed, BayerPattern::BGGR },
        { libcamera::formats::SRGGB12_CSI2P, RawBitDepth::Bits12, PixelPacking::Csi2Packed, BayerPattern::RGGB },
        { libcamera::formats::SGRBG12_CSI2P, RawBitDepth::Bits12, PixelPacking::Csi2Packed, BayerPattern::GRBG },
        { libcamera::formats::SGBRG12_CSI2P, RawBitDepth::Bits12, PixelPacking::Csi2Packed, BayerPattern::GBRG },
        { libcamera::formats::SBGGR12_CSI2P, RawBitDepth::Bits12, PixelPacking::Csi2Packed, BayerPattern::BGGR },
        { libcamera::formats::SRGGB10, RawBitDepth::Bits10, PixelPacking::Unpacked, BayerPattern::RGGB },
        { libcamera::formats::SGRBG10, RawBitDepth::Bits10, PixelPacking::Unpacked, BayerPattern::GRBG },
        { libcamera::formats::SGBRG10, RawBitDepth::Bits10, PixelPacking::Unpacked, BayerPattern::GBRG },
        { libcamera::formats::SBGGR10, RawBitDepth::Bits10, PixelPacking::Unpacked, BayerPattern::BGGR },
        { libcamera::formats::SRGGB12, RawBitDepth::Bits12, PixelPacking::Unpacked, BayerPattern::RGGB },
        { libcamera::formats::SGRBG12, RawBitDepth::Bits12, PixelPacking::Unpacked, BayerPattern::GRBG },
        { libcamera::formats::SGBRG12, RawBitDepth::Bits12, PixelPacking::Unpacked, BayerPattern::GBRG },
        { libcamera::formats::SBGGR12, RawBitDepth::Bits12, PixelPacking::Unpacked, BayerPattern::BGGR },
        { libcamera::formats::SRGGB16, RawBitDepth::Bits16, PixelPacking::Unpacked, BayerPattern::RGGB },
        { libcamera::formats::SGRBG16, RawBitDepth::Bits16, PixelPacking::Unpacked, BayerPattern::GRBG },
        { libcamera::formats::SGBRG16, RawBitDepth::Bits16, PixelPacking::Unpacked, BayerPattern::GBRG },
        { libcamera::formats::SBGGR16, RawBitDepth::Bits16, PixelPacking::Unpacked, BayerPattern::BGGR },
    }};

    const auto it = std::find_if(kFormats.begin(), kFormats.end(), [&format](const FormatInfo &info) {
        return info.format == format;
    });
    if (it == kFormats.end())
    {
        const std::string formatName = format.toString();
        if (formatName.find("PISP_COMP1") == std::string::npos)
            return false;
        if (formatName.rfind("MONO", 0) == 0) {
            *bitDepth = RawBitDepth::Bits16;
            *packing = PixelPacking::PispCompressed1;
            *pattern = BayerPattern::Monochrome;
            return true;
        }

        // Raspberry Pi / downstream libcamera forks have renamed these formats
        // over time (for example RGGB16_PISP_COMP1 -> RGGB_PISP_COMP1). Match
        // by runtime name so ApertarCore builds against both variants.
        if (formatName.rfind("RGGB", 0) == 0) {
            *bitDepth = RawBitDepth::Bits16;
            *packing = PixelPacking::PispCompressed1;
            *pattern = BayerPattern::RGGB;
            return true;
        }
        if (formatName.rfind("GRBG", 0) == 0) {
            *bitDepth = RawBitDepth::Bits16;
            *packing = PixelPacking::PispCompressed1;
            *pattern = BayerPattern::GRBG;
            return true;
        }
        if (formatName.rfind("GBRG", 0) == 0) {
            *bitDepth = RawBitDepth::Bits16;
            *packing = PixelPacking::PispCompressed1;
            *pattern = BayerPattern::GBRG;
            return true;
        }
        if (formatName.rfind("BGGR", 0) == 0) {
            *bitDepth = RawBitDepth::Bits16;
            *packing = PixelPacking::PispCompressed1;
            *pattern = BayerPattern::BGGR;
            return true;
        }
        return false;
    }

    *bitDepth = it->bitDepth;
    *packing = it->packing;
    *pattern = it->pattern;
    return true;
}

const char *pixelPackingName(PixelPacking packing)
{
    switch (packing) {
    case PixelPacking::Unpacked:
        return "unpacked";
    case PixelPacking::Csi2Packed:
        return "csi2_packed";
    case PixelPacking::PispCompressed1:
        return "pisp_comp1";
    }

    return "unknown";
}

// What a take's CineMate Log would be, from the settings and the configured raw stream. Empty when Log is off or
// the stream cannot carry it (the cDNG copy worker can only map unpacked 16-bit containers). One test for
// buildCdngLogTake (talkative: it logs why) and CameraController::cdngLogApplicable (quiet).
struct CdngLogPlan {
    cdnglog::Params params;
    unsigned source = 0;
    unsigned target = 0;
    bool lossy = false;
    bool codes12 = false;
    bool pisp = false;
};

std::optional<CdngLogPlan> planCdngLog(const CaptureSettings &settings, SensorFamily sensorFamily,
                                       PixelPacking packing, RawBitDepth streamDepth,
                                       uint8_t unpackedBytesPerSample, bool verbose)
{
    const unsigned target = cdngLogBits(settings);
    if (target == 0)
        return std::nullopt;
    const bool lossy = settings.recordingFormat == RecordingFormat::LossyDng;
    const bool codes12 = !lossy && clearHdrStoresCodes12(settings);
    // SDR cDNG arrives PiSP-compressed on the Pi 5; the copy worker decodes it before the lookup (the stream depth
    // is then the sensor's own, 10 or 12, as the Lossy encoder reads it).
    const bool pisp = !lossy && !settings.clearHdr && packing == PixelPacking::PispCompressed1;
    if (!lossy && !pisp && (packing != PixelPacking::Unpacked || unpackedBytesPerSample != 2u)) {
        if (verbose)
            std::cerr << "ApertarCore CineMate Log: " << pixelPackingName(packing)
                      << " raw stream cannot be mapped on the copy worker, recording linear\n";
        return std::nullopt;
    }
    // The depth the samples really have: the Lossy encoder reads sampleBits (rawBitDepth); a cDNG copy reads the
    // stream's own storage depth, and the CCMP stream is linear 16-bit (libcamera expands the codes).
    const unsigned source = codes12 ? 16u : lossy ? settings.rawBitDepth : static_cast<unsigned>(streamDepth);
    if (!codes12 && !lossy && source != settings.rawBitDepth)
        return std::nullopt;
    int black;
    int white;
    if (settings.clearHdr && source == 16u) {
        black = ccmp::kBlack16;  // libcamera's Clear HDR expansion: black 3200, white 65520
        white = 65520;
    } else {
        // Same source and scaling as the black level the DNG carries today (tuning first, else the sensor table).
        const float base = activeTuningBlackLevels().value_or(blackLevelsForSensor(sensorFamily))[0];
        black = static_cast<int>(std::lround(blackLevelForSampleBits(base, source)));
        white = source >= 16u ? 65535 : static_cast<int>((1u << source) - 1u);
    }
    const auto params = cdnglog::makeParams(static_cast<int>(source), static_cast<int>(target), black, white);
    if (!params) {
        if (verbose)
            std::cerr << "ApertarCore CineMate Log: no curve for " << source << "->" << target
                      << " bit, recording linear\n";
        return std::nullopt;
    }
    return CdngLogPlan{*params, source, target, lossy, codes12, pisp};
}

// Null when Log is off, or when this stream cannot carry it; the take then records linear, as without Log.
std::shared_ptr<const CdngLogTake> buildCdngLogTake(const CaptureSettings &settings, SensorFamily sensorFamily,
                                                    PixelPacking packing, RawBitDepth streamDepth,
                                                    uint8_t unpackedBytesPerSample)
{
    const auto plan = planCdngLog(settings, sensorFamily, packing, streamDepth, unpackedBytesPerSample, true);
    if (!plan)
        return nullptr;
    const unsigned target = plan->target;
    const bool lossy = plan->lossy;
    const bool codes12 = plan->codes12;
    const auto params = std::optional<cdnglog::Params>(plan->params);
    auto take = std::make_shared<CdngLogTake>();
    take->params = *params;
    take->codes12 = codes12;
    take->pisp = plan->pisp;
    take->viewDepth = codes12 ? RawBitDepth::Bits12 : streamDepth;
    if (plan->pisp) {
        // The decoded samples are MSB-aligned 16-bit: index through value >> (16 - source) first.
        std::vector<uint16_t> toSource(65536);
        const unsigned down = 16u - plan->source;
        for (size_t value = 0; value < toSource.size(); ++value)
            toSource[value] = static_cast<uint16_t>(value >> down);
        take->tables = cdnglog::buildTables(*params);
        take->copyTable = cdnglog::containerTable(take->tables.forward, target == 8u ? 8u : 0u, toSource);
    } else if (codes12) {
        take->tables = cdnglog::buildComposed(*params, ccmp::expansionTable());
        take->copyTable = cdnglog::containerTable(take->tables.forward, 0, ccmp::compressionLut());
    } else {
        take->tables = cdnglog::buildTables(*params);
        if (!lossy)
            take->copyTable = cdnglog::containerTable(take->tables.forward, target == 8u ? 8u : 0u);
    }
    if (take->tables.forward.empty() || (!lossy && take->copyTable.empty()))
        return nullptr;
    std::cerr << "ApertarCore " << params->describe() << (codes12 ? " composed with the CCMP expansion" : "")
              << (lossy ? " (Lossy DNG)" : "") << (plan->pisp ? " (decoded from the PiSP-compressed stream)" : "") << "\n";
    return take;
}

CdngEncoder::Metadata metadataFromRequest(const CaptureSettings &settings,
                                          const libcamera::ControlList &metadata,
                                          uint64_t frameIndex,
                                          int64_t sensorTimestampUs,
                                          uint64_t wallClockTimestampUs,
                                          SensorFamily sensorFamily,
                                          const std::string &dngModel,
                                          const WhiteBalanceMeasurement &whiteBalance,
                                          bool monochrome = false)
{
    CdngEncoder::Metadata out;
    const std::string &cameraModel = cachedCameraModel();
    const std::string &cameraSerial = cachedPiSerial();
    out.frameIndex = frameIndex;
    out.sensorTimestampUs = sensorTimestampUs;
    out.wallClockTimestampUs = wallClockTimestampUs;
    out.timecodeMode = settings.timecodeMode;
    out.fps = settings.fps;
    out.iso = settings.iso;
    out.shutterUs = settings.shutterUs;
    out.whiteBalanceKelvin = whiteBalance.kelvin;
    out.make = "Apertar";
    out.model = cameraModel;
    out.sensorModel = dngModel;
    out.uniqueCameraModel = uniqueCameraModelForSensor(sensorFamily, dngModel);
    out.serial = cameraSerial;
    out.hasBlackLevels = true;
    auto blackLevels = blackLevelsForSensor(sensorFamily);
    bool hasFrameBlackLevels = false;
    if (auto levels = metadata.get(libcamera::controls::SensorBlackLevels);
        levels && levels->size() == 4 &&
        std::all_of(levels->begin(), levels->end(), [](int32_t value) {
            return value >= 0 && value <= 65535;
        })) {
        // libcamera reports R, Gr, Gb, B on a left-shifted 16-bit scale.
        for (size_t i = 0; i < blackLevels.size(); ++i)
            blackLevels[i] = static_cast<float>((*levels)[i]) / 16.0f;
        hasFrameBlackLevels = true;
    }
    if (!hasFrameBlackLevels) {
        if (auto tuningLevels = activeTuningBlackLevels())
            blackLevels = *tuningLevels;
    }
    std::copy(blackLevels.begin(), blackLevels.end(), std::begin(out.blackLevels));
    if (clearHdrStoresCodes12(settings) && sensorFamily == SensorFamily::Imx585) {
        // Under a LinearizationTable the black and white levels describe the table's output.
        out.linearizationTable = std::span<const uint16_t>(ccmp::expansionTable());
        for (float &level : out.blackLevels)
            level = static_cast<float>(ccmp::kBlack16);
        out.blackLevelsOnContainerScale = true;
    }
    out.colourGains[0] = whiteBalance.red;
    out.colourGains[1] = whiteBalance.blue;
    out.cameraLabel = cachedCameraLabel();
    out.lens = currentLensMetadata();   // the lens snapshot: a seqlock read, no lock and no I/O on this path

    if (auto gain = metadata.get(libcamera::controls::AnalogueGain))
        out.analogueGain = *gain;
    if (settings.isoAuto && std::isfinite(out.analogueGain) && out.analogueGain > 0.0f)
        out.iso = static_cast<uint32_t>(std::clamp(std::lround(out.analogueGain * 100.0f), 1l, 65535l));
    if (auto gain = metadata.get(libcamera::controls::DigitalGain))
        out.digitalGain = *gain;
    if (auto exposure = metadata.get(libcamera::controls::ExposureTime))
        out.shutterUs = static_cast<uint32_t>(*exposure);
    if (auto temperature = metadata.get(libcamera::controls::ColourTemperature);
        temperature && *temperature > 0) {
        out.whiteBalanceKelvin = static_cast<uint32_t>(*temperature);
    }
    if (auto gains = metadata.get(libcamera::controls::ColourGains);
        gains && gains->size() >= 2) {
        const float red = (*gains)[0];
        const float blue = (*gains)[1];
        if (std::isfinite(red) && red > 0.0f)
            out.colourGains[0] = red;
        if (std::isfinite(blue) && blue > 0.0f)
            out.colourGains[1] = blue;
    }
    if (monochrome) {
        out.uniqueCameraModel = "Apertar " + dngModel + " Monochrome";
        out.colourGains[0] = out.colourGains[1] = 1.0f;
        return out;
    }
    if (sensorFamily != SensorFamily::Imx585) {
        if (auto matrix = metadata.get(libcamera::controls::ColourCorrectionMatrix); matrix && matrix->size() >= 9) {
            out.hasColourMatrix = true;
            for (size_t i = 0; i < 9; ++i)
                out.colourMatrix[i] = (*matrix)[i];
            if (settings.previewExposureReference) {
                // The frame CCM includes the preview gamut; DNG needs sensor -> Rec709.
                std::array<float, 9> source;
                std::copy_n(out.colourMatrix, 9, source.begin());
                for (size_t row = 0; row < 3; ++row)
                    for (size_t col = 0; col < 3; ++col) {
                        double value = 0;
                        for (size_t k = 0; k < 3; ++k)
                            value += settings.previewExposureReference->toRec709[row * 3 + k] * source[k * 3 + col];
                        out.colourMatrix[row * 3 + col] = static_cast<float>(value);
                    }
            }
        }
    }
    if (auto profile = encoderColorProfileForSensor(out.sensorModel, out.whiteBalanceKelvin)) {
        if (profile->hasCcm) {
            out.hasColourMatrix = true;
            std::copy(profile->ccm.begin(), profile->ccm.end(), std::begin(out.colourMatrix));
        }
        // Keep the runtime CCM in its own RGB space. DNG ColorMatrix is
        // XYZ -> native RAW and is selected separately by the DNG writer.
        if (profile->hasForwardMatrix1) {
            out.hasForwardMatrix1 = true;
            std::copy(profile->forwardMatrix1.begin(), profile->forwardMatrix1.end(), std::begin(out.forwardMatrix1));
        }
        if (profile->hasForwardMatrix2) {
            out.hasForwardMatrix2 = true;
            std::copy(profile->forwardMatrix2.begin(), profile->forwardMatrix2.end(), std::begin(out.forwardMatrix2));
        }
        out.calibrationIlluminant1 = profile->illuminant1;
        out.calibrationIlluminant2 = profile->illuminant2;
    }

    return out;
}

#endif // APERTARCORE_HAS_LIBCAMERA
// The write queue's live level, readable without any lock: the controller's main mutex is held for the whole
// drain after a take stops, which is exactly when the buffer bar is needed. Written by DngRecordingQueue under
// its own mutex; read by CameraController::frameBufferStatus().
struct FrameBufferGauge {
    // used/capacity are FRAMES in "frames" mode and BYTES in "ram" mode (`ram`). Every consumer (WebUI, touch
    // UI, /api/buffer) only uses used/capacity as a fraction, so the unit change is harmless.
    std::atomic<uint64_t> used{0};      // the number hasCapacityForFrame/enqueue compare: queue_.size() or queuedBytes_
    std::atomic<uint64_t> capacity{0};  // maxQueuedFrames_ or the byte budget of the last take
    std::atomic<bool> ram{false};       // the last take ran the byte-budgeted queue; kept until the next take starts
    std::atomic<bool> active{false};    // the queue accepts frames (a take is running)
    std::atomic<bool> framesMode{false};  // last answer of "is the configured format queue-backed"
};

FrameBufferGauge &frameBufferGauge()
{
    static FrameBufferGauge gauge;
    return gauge;
}

#if APERTARCORE_HAS_LIBCAMERA
class DngRecordingQueue {
public:
    explicit DngRecordingQueue(RecordingDropWarning *warning = nullptr) : dropWarning_(warning) {}
    struct Stats {
        uint64_t enqueued = 0;
        uint64_t written = 0;
        uint64_t droppedQueueFull = 0;
        uint64_t discardedOnStop = 0;
        uint64_t writeFailures = 0;
        uint64_t discardedOnFailure = 0;   // queued frames thrown away when the first write failed
        uint64_t skippedAfterFailure = 0;  // frames the camera offered after the failure latched
        uint64_t currentQueueDepth = 0;
        uint64_t peakQueueDepth = 0;
        bool ramMode = false;
        uint64_t peakQueueBytes = 0;
        uint64_t queueBudgetBytes = 0;
        uint64_t maxQueueDepth = 0;
    };

    ~DngRecordingQueue()
    {
        stop();
        // Writers left behind by a dead-medium stop still use this queue's members
        // (exitMutex_, mutex_) when they return; give them the dead-medium time again.
        {
            const auto limit = std::chrono::milliseconds(unsignedEnvValue("APERTAR_DEAD_MEDIUM_STOP_MS", 2000, 100, 600000));
            std::unique_lock<std::mutex> lock(exitMutex_);
            if (!exitCv_.wait_for(lock, limit, [this] { return liveWorkers_.load(std::memory_order_acquire) == 0; }))
                std::cerr << "ApertarCore recording: detached writers still running ("
                          << liveWorkers_.load(std::memory_order_acquire) << ") as the queue is destroyed\n";
        }
        unregisterFlushAbort();
    }

    bool start(const std::string &mediaRoot, const CaptureSettings &settings, std::string *error)
    {
        try {
            return startAtFolder(allocateClipFolder(mediaRoot, settings), settings, error);
        } catch (const std::exception &e) {
            if (error)
                *error = e.what();
            return false;
        }
    }

    bool startAtFolder(const std::filesystem::path &folderPath, const CaptureSettings &settings, std::string *error)
    {
        stop();
        // Writers left behind by a dead-medium stop still use this queue's state
        // until the kernel fails their I/O; a new take must not share it with them.
        if (const unsigned int stranded = liveWorkers_.load(std::memory_order_acquire); stranded > 0) {
            if (error)
                *error = "The previous take's writers are still blocked on the removed medium (" +
                    std::to_string(stranded) + "). Try again in a moment.";
            return false;
        }

        settings_ = settings;
        cdngLog_ = std::move(nextCdngLog_);  // set by the session just before; null = Log off
        recordingFormat_ = settings.recordingFormat;
        frameIndex_ = 0;
        firstFrameTimestampUs_ = 0;
        lastFrameTimestampUs_ = 0;
        indexJumps_.store(0, std::memory_order_relaxed);
        droppedFrames_ = 0;
        enqueuedFrames_ = 0;
        writtenFrames_ = 0;
        writeFailures_ = 0;
        markWriteProgress();
        failure_.reset();
        failed_.store(false, std::memory_order_relaxed);
        fault_.store(MediaFault::None, std::memory_order_relaxed);
        mediumGone_.store(false, std::memory_order_relaxed);
        discardedOnFailureFrames_ = 0;
        skippedAfterFailure_.store(0, std::memory_order_relaxed);
        lossyFailuresSeen_.store(LossyDngEncoder::diskWriteFailures(), std::memory_order_relaxed);
        losslessTimedJobs_ = 0;
        losslessWorkerWallUs_ = 0;
        losslessWorkerCpuUs_ = 0;
        losslessMaxWorkerWallUs_ = 0;
        losslessEncodeWallUs_ = 0;
        losslessDecodeWallUs_ = 0;
        losslessEntropyWallUs_ = 0;
        losslessPayloadWriteWallUs_ = 0;
        losslessContainerWallUs_ = 0;
        losslessPayloadBytes_ = 0;
        losslessProfiledSourceRows_ = 0;
        losslessTileWrites_ = 0;
        discardedOnStopFrames_ = 0;
        maxObservedQueueDepth_ = 0;
        active_.store(false, std::memory_order_release);
        frameBufferGauge().active.store(false, std::memory_order_release);
        stopping_ = false;
        registerFlushAbort();

        try {
            folderPath_ = folderPath;
            std::filesystem::create_directories(folderPath_);
            clipName_ = folderPath_.filename().string();
            folderPathString_ = folderPath_.string();
            mlvPathString_ = (folderPath_ / (clipName_ + ".MLV")).string();
        } catch (const std::exception &e) {
            if (error)
                *error = e.what();
            return false;
        }

        // Frames per folder: env APERTAR_CDNG_FRAMES_PER_FOLDER, else [storage] frames_per_folder, else 0; per take.
        // N > 0: frame f goes to part_<f / N>/ (FramePath.hpp), part_000 and the .parts marker are made here.
        framesPerFolder_ = 0;
        {
            std::lock_guard<std::mutex> partLock(partMutex_);
            partsCreated_.clear();
        }
        splitMode_ = bufferbudget::SplitMode::Off;
        if (recordingFormat_ != RecordingFormat::Mlv && !prerollTake_.load(std::memory_order_acquire)) {
            const char *const env = std::getenv("APERTAR_CDNG_FRAMES_PER_FOLDER");
            if (env && *env && !framepath::parseFramesPerFolder(env))
                std::cerr << "ApertarCore recording: APERTAR_CDNG_FRAMES_PER_FOLDER=" << env
                          << " is not 0 or a whole number from 100 to 100000: one folder\n";
            const bufferbudget::BufferConf conf = loadBufferConf();
            splitMode_ = bufferbudget::requestedSplitMode(env, conf);
            const bool fatLike = mediaProfile_.filesystem == MediaFilesystem::Exfat || mediaProfile_.filesystem == MediaFilesystem::Vfat;
            framesPerFolder_ = bufferbudget::framesPerFolderForTake(splitMode_, bufferbudget::requestedFramesPerFolder(env, conf),
                                                                    true, fatLike, settings.fps, settings.fpsSpeedRamp);
        }
        if (framesPerFolder_ > 0) {
            std::error_code partEc;
            std::filesystem::create_directory(folderPath_ / framepath::partDirName(0), partEc);
            if (partEc) {
                if (error)
                    *error = "Could not create " + (folderPath_ / framepath::partDirName(0)).string() + ": " + partEc.message();
                return false;
            }
            {
                std::lock_guard<std::mutex> partLock(partMutex_);
                partsCreated_.insert(0);
            }
            std::ofstream marker(folderPath_ / framepath::kMarkerName, std::ios::trunc);
            marker << "frames_per_folder=" << framesPerFolder_ << "\npattern=" << clipName_ << "_%09d.dng\n";
        }

        const unsigned int hardwareThreads = std::thread::hardware_concurrency();
        const unsigned int formatWorkerCount = std::max(2u, std::min(4u, hardwareThreads));
        // Uncompressed cDNG is storage-bound: the medium decides how many writers make
        // sense (ext4 keeps 4, exFAT/NTFS get 2; T29 measures). Env wins, then the
        // media profile, then the format default.
        const unsigned int normalWorkerCount = unsignedEnvValue("APERTAR_CDNG_UNCOMPRESSED_WORKERS",
            mediaProfile_.known() ? std::min(mediaProfile_.writer.workers, formatWorkerCount) : formatWorkerCount, 1, 8);
        const bool losslessCdng = recordingFormat_ == RecordingFormat::Cdng &&
            settings_.cdngCompression == CdngCompression::LosslessJpeg;
        const bool compressedDng = losslessCdng || recordingFormat_ == RecordingFormat::LossyDng;
        const unsigned int defaultQueueFrames = compressedDng && hardwareThreads >= 4
            ? 24u
            : (mediaProfile_.known() ? mediaProfile_.writer.queueFrames : 12u);
        maxQueuedFrames_ = unsignedEnvValue(
            "APERTAR_CDNG_QUEUE_FRAMES", defaultQueueFrames, 4, 64);
        planQueueBuffer();
        frameBufferGauge().capacity.store(ramMode_ ? queueBudgetBytes_ : maxQueuedFrames_, std::memory_order_relaxed);
        frameBufferGauge().ram.store(ramMode_, std::memory_order_relaxed);
        frameBufferGauge().used.store(0, std::memory_order_relaxed);
        // One extra lossless worker overlaps tile-write and scheduling stalls
        // while the other workers remain CPU-active.
        const unsigned int defaultLosslessWorkers = hardwareThreads >= 4
            ? std::min(8u, hardwareThreads + 1u)
            : formatWorkerCount;
        // Lossy DNG is CPU-bound and does not benefit from oversubscribing the
        // four-core Pi. Leave one worker per core so capture can be scheduled
        // promptly; lossless cDNG keeps its separately measured extra worker.
        const unsigned int defaultLossyWorkers = std::max(1u, std::min(4u, hardwareThreads));
        const unsigned int workerCount = recordingFormat_ == RecordingFormat::Mlv
            ? 1u
            : (losslessCdng
                   ? unsignedEnvValue("APERTAR_CDNG_WORKERS", defaultLosslessWorkers, 1, 8)
                   : (recordingFormat_ == RecordingFormat::LossyDng
                          ? unsignedEnvValue("APERTAR_LOSSYDNG_WORKERS", defaultLossyWorkers, 1, 8)
                          : normalWorkerCount));
        workerCount_ = workerCount;
        workers_.reserve(workerCount);
        warmRawPool();   // the idle pool, allocated before any writer or copy worker runs
        // Once a second, fsync the files written since the last tick and then the
        // clip folder, so a pull or a crash leaves readable frames up to about a
        // second before it; the data is already on its way (startWriteback). syncfs
        // here waited for every page in flight and stalled the writers: 782 queue
        // drops in 3 min (C0005, 2026-10-26).
        {
            std::lock_guard<std::mutex> filesLock(writtenFilesMutex_);
            writtenFiles_.clear();
        }
        // Opened before the writers start: they read mediaDirFd_ (noteWrittenFile).
        // env > media tuning file > 1000; read per take.
        const MediaTune mediaTune = mediaTuneForConfiguredRoot();
        const unsigned int syncMs = unsignedEnvValue("APERTAR_MEDIA_SYNC_MS", mediaTune.syncMs.value_or(1000u), 0, 60000);
        if (syncMs > 0) {
            mediaDirFd_ = ::open(folderPathString_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (mediaDirFd_ >= 0)
                spawnWorker([this, syncMs, fd = mediaDirFd_] { syncLoop(fd, std::chrono::milliseconds(syncMs)); });
        } else if (dngPageCacheDrop() == DngPageCacheDrop::Sync) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                std::cerr << "ApertarCore recording: APERTAR_DNG_DONTNEED=sync needs the sync thread (APERTAR_MEDIA_SYNC_MS > 0); "
                             "written frames stay in the page cache until the kernel reclaims them\n";
            }
        }
        for (unsigned int i = 0; i < workerCount; ++i)
            spawnWorker([this] { workerLoop(); });
        {
            std::lock_guard<std::mutex> lock(copyMutex_);
            copyStopping_ = false;
            heldRequests_ = 0;
        }
        droppedNoRequestSlot_.store(0, std::memory_order_relaxed);
        const unsigned int copyWorkers = unsignedEnvValue("APERTAR_RAW_COPY_WORKERS", 1, 1, 2);
        for (unsigned int i = 0; i < copyWorkers; ++i)
            copyThreads_.emplace_back(&DngRecordingQueue::copyLoop, this);
        active_.store(true, std::memory_order_release);
        frameBufferGauge().active.store(true, std::memory_order_release);

        std::cerr << "ApertarCore recording clip: " << folderPath_.string()
                  << " format=" << toString(recordingFormat_)
                  << " compression=" << (recordingFormat_ == RecordingFormat::Cdng ? toString(settings_.cdngCompression)
                                      : recordingFormat_ == RecordingFormat::LossyDng ? toWireValue(settings_.lossyDngRatio)
                                      : "none");
        std::cerr << " media_class=" << mediaClassName(mediaProfile_.mediaClass)
                  << " media_fs=" << mediaFilesystemName(mediaProfile_.filesystem)
                  << " dontneed=" << (dngPageCacheDrop() == DngPageCacheDrop::Writer ? "writer"
                                      : dngPageCacheDrop() == DngPageCacheDrop::Off ? "off"
                                      : "sync")
                  << " writeback=" << (startWritebackPerFrame() ? "on" : "off")
                  << " sync_ms=" << syncMs
                  << " tune_override=" << (mediaTune.overrideFound ? "yes" : "no")
                  << " split=" << bufferbudget::splitModeName(splitMode_)
                  << " frames_per_folder=" << framesPerFolder_;
        if (fpsLimitProbeOnly())
            std::cerr << " fps_limit=probe";
        if (recordingFormat_ == RecordingFormat::Cdng && settings_.cdngCompression == CdngCompression::LosslessJpeg) {
            std::cerr << " worker_nice=" << unsignedEnvValue("APERTAR_CDNG_WORKER_NICE", 0, 0, 19);
            std::cerr << " workers=" << workerCount_;
            std::cerr << " queue=" << maxQueuedFrames_;
            std::cerr << " tile_rows=" << CdngEncoder::losslessTileRows();
            std::cerr << " encoder=quad_single_pass";
#if defined(NDEBUG)
            std::cerr << " build=release";
#else
            std::cerr << " build=debug";
#endif
        } else if (recordingFormat_ == RecordingFormat::LossyDng) {
            std::cerr << " workers=" << workerCount_;
            std::cerr << " queue=" << maxQueuedFrames_;
            std::cerr << " encoder=quantized_sof3";
        }
        std::cerr << "\n";
        return true;
    }

    static std::filesystem::path reserveClipFolder(const std::string &mediaRoot,
                                                   RecordingFormat format)
    {
        return allocateClipFolder(mediaRoot, format);
    }

    static std::filesystem::path reserveClipFolder(const std::string &mediaRoot,
                                                   const CaptureSettings &settings,
                                                   const std::string &sensor = std::string())
    {
        return allocateClipFolder(mediaRoot, settings, sensor);
    }

    // mediumDead: the medium is gone (yank, unmount under us). Nothing that would
    // reopen, rename or fsync a file on it runs; the workers just drain and exit.
    void stop(bool mediumDead = false)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!active_.load(std::memory_order_acquire) && workers_.empty() && !stopping_)
                return;
        }
        if (mediumDead)
            mediumGone_.store(true, std::memory_order_release);
        const auto stopStarted = std::chrono::steady_clock::now();
        active_.store(false, std::memory_order_release);
        frameBufferGauge().active.store(false, std::memory_order_release);
        stopCopyWorkers();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();

        // On a dead medium a writer can sit in write() until the kernel gives up
        // on the device (NVMe: its I/O timeout and reset), and joining it would
        // hold every lock above this call that long. Wait a bounded time, then
        // leave the stuck ones behind; startAtFolder refuses until they are gone.
        // A writer that makes no progress for the stall time while we wait marks
        // the medium gone too: this stop may be the user's, before any fault.
        bool joinAll = true;
        {
            const auto workersDone = [this] { return liveWorkers_.load(std::memory_order_acquire) == 0; };
            const auto limit = std::chrono::milliseconds(unsignedEnvValue("APERTAR_DEAD_MEDIUM_STOP_MS", 2000, 100, 600000));
            std::unique_lock<std::mutex> lock(exitMutex_);
            while (!workersDone()) {
                if (mediumGone_.load(std::memory_order_acquire)) {
                    joinAll = exitCv_.wait_for(lock, limit, workersDone);
                    break;
                }
                if (const int64_t stalledMs = msSinceWriteProgress(); stalledMs > writeStallLimitMs()) {
                    lock.unlock();
                    std::cerr << "ApertarCore recording stop: no frame written for " << stalledMs
                              << " ms, treating the medium as gone\n";
                    failRecording("Media stopped responding: nothing was written for " +
                                  std::to_string(stalledMs / 1000) + " s.", MediaFault::Removed);
                    lock.lock();
                    continue;
                }
                exitCv_.wait_for(lock, std::chrono::milliseconds(200), workersDone);
            }
        }
        if (joinAll) {
            for (std::thread &worker : workers_) {
                if (worker.joinable())
                    worker.join();
            }
        } else {
            std::cerr << "ApertarCore recording stop: " << liveWorkers_.load(std::memory_order_acquire)
                      << " writer(s) still blocked on the removed medium, left behind\n";
            for (std::thread &worker : workers_) {
                if (worker.joinable())
                    worker.detach();
            }
        }
        workers_.clear();
        trimRawPoolToIdle();
        // A sync thread left behind may still use its descriptor.
        if (mediaDirFd_ >= 0 && joinAll)
            ::close(mediaDirFd_);
        mediaDirFd_ = -1;
        if (recordingFormat_ == RecordingFormat::LossyDng) {
            if (mediumGone_.load(std::memory_order_acquire))
                LossyDngEncoder::abandonWrites();
            else
                LossyDngEncoder::drainWrites();
        }

        const Stats summary = stats();
        if (summary.enqueued > 0 || summary.written > 0 || summary.droppedQueueFull > 0 ||
            summary.discardedOnStop > 0 || summary.writeFailures > 0 ||
            summary.discardedOnFailure > 0 || summary.skippedAfterFailure > 0) {
            std::cerr << "ApertarCore recording stats: "
                      << "enqueued=" << summary.enqueued
                      << " written=" << summary.written
                      << " dropped_queue_full=" << summary.droppedQueueFull
                      << " discarded_on_stop=" << summary.discardedOnStop
                      << " write_failures=" << summary.writeFailures
                      << " discarded_on_failure=" << summary.discardedOnFailure
                      << " skipped_after_failure=" << summary.skippedAfterFailure
                      << " dropped_copy_slot=" << droppedNoRequestSlot_.load(std::memory_order_relaxed)
                      << " index_jumps=" << indexJumps_.load(std::memory_order_relaxed)
                      << " fault=" << mediaFaultName(fault_.load(std::memory_order_acquire))
                      << " peak_queue=" << summary.peakQueueDepth << "/" << summary.maxQueueDepth;
            if (summary.ramMode)
                std::cerr << " queue_bytes_peak=" << summary.peakQueueBytes
                          << " queue_budget=" << summary.queueBudgetBytes;
            std::cerr << "\n";
        }
        const uint64_t timedJobs = losslessTimedJobs_.load(std::memory_order_relaxed);
        if (timedJobs > 0) {
            // std::cerr is shared: leave its float format as found, or every later double on it prints fixed.
            const std::ios_base::fmtflags flags = std::cerr.flags();
            const std::streamsize precision = std::cerr.precision();
            const double averageWallUs = static_cast<double>(
                losslessWorkerWallUs_.load(std::memory_order_relaxed)) / timedJobs;
            const double averageCpuUs = static_cast<double>(
                losslessWorkerCpuUs_.load(std::memory_order_relaxed)) / timedJobs;
            const double estimatedCapacityFps = averageWallUs > 0.0
                ? static_cast<double>(workerCount_) * 1000000.0 / averageWallUs
                : 0.0;
            std::cerr << "ApertarCore lossless timing: jobs=" << timedJobs
                      << std::fixed << std::setprecision(2)
                      << " avg_wall_ms=" << averageWallUs / 1000.0
                      << " avg_thread_cpu_ms=" << averageCpuUs / 1000.0
                      << " avg_wait_or_preempt_ms=" << std::max(0.0, averageWallUs - averageCpuUs) / 1000.0
                      << " max_wall_ms="
                      << static_cast<double>(losslessMaxWorkerWallUs_.load(std::memory_order_relaxed)) / 1000.0
                      << " estimated_capacity_fps=" << estimatedCapacityFps
                      << std::defaultfloat << "\n";
            const double payloadMiB = static_cast<double>(
                losslessPayloadBytes_.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
            std::cerr << "ApertarCore lossless phases: jobs=" << timedJobs
                      << std::fixed << std::setprecision(2)
                      << " avg_encode_ms="
                      << static_cast<double>(losslessEncodeWallUs_.load(std::memory_order_relaxed)) / timedJobs / 1000.0
                      << " avg_payload_write_ms="
                      << static_cast<double>(losslessPayloadWriteWallUs_.load(std::memory_order_relaxed)) / timedJobs / 1000.0
                      << " avg_container_ms="
                      << static_cast<double>(losslessContainerWallUs_.load(std::memory_order_relaxed)) / timedJobs / 1000.0
                      << " avg_payload_mib=" << payloadMiB / timedJobs
                      << " tile_writes_per_frame="
                      << static_cast<double>(losslessTileWrites_.load(std::memory_order_relaxed)) / timedJobs
                      << std::defaultfloat << "\n";
            if (losslessProfiledSourceRows_.load(std::memory_order_relaxed) > 0) {
                const double decodeUs = static_cast<double>(
                    losslessDecodeWallUs_.load(std::memory_order_relaxed));
                const double entropyUs = static_cast<double>(
                    losslessEntropyWallUs_.load(std::memory_order_relaxed));
                const double encodeUs = static_cast<double>(
                    losslessEncodeWallUs_.load(std::memory_order_relaxed));
                std::cerr << "ApertarCore lossless detail: jobs=" << timedJobs
                          << std::fixed << std::setprecision(2)
                          << " avg_pisp_decode_ms=" << decodeUs / timedJobs / 1000.0
                          << " avg_jpeg_entropy_ms=" << entropyUs / timedJobs / 1000.0
                          << " avg_tile_setup_finish_ms="
                          << std::max(0.0, encodeUs - decodeUs - entropyUs) / timedJobs / 1000.0
                          << " profiled_source_rows="
                          << losslessProfiledSourceRows_.load(std::memory_order_relaxed)
                          << std::defaultfloat << "\n";
            }
            std::cerr.flags(flags);
            std::cerr.precision(precision);
        }
        const double stopSeconds =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - stopStarted).count();
        if (stopSeconds > 0.20) {
            const std::ios_base::fmtflags flags = std::cerr.flags();
            const std::streamsize precision = std::cerr.precision();
            std::cerr << "ApertarCore recorder stop time: "
                      << std::fixed << std::setprecision(3) << stopSeconds
                      << "s format=" << toString(recordingFormat_)
                      << " discarded_on_stop=" << summary.discardedOnStop
                      << "\n";
            std::cerr.flags(flags);
            std::cerr.precision(precision);
        }

        unregisterFlushAbort();   // before mutex_: abortSafetyFlush takes the registry mutex first, then mutex_
        std::lock_guard<std::mutex> lock(mutex_);
        assert(!queue_.empty() || queuedBytes_ == 0);
        queue_.clear();
        queuedBytes_ = 0;
        frameBufferGauge().used.store(0, std::memory_order_relaxed);
        bufferbudget::safetyStopState().active.store(false, std::memory_order_release);   // drained (or discarded)
        // The raw copy pool survives the take: the next take's first frames would
        // otherwise allocate and page in 16.6 MB each on libcamera's completion thread.
        workerCount_ = 0;
        // Writers left behind on a medium called gone still wait on this flag. Clearing it sent one that was only
        // slow (a nearly full NVMe, 5 s without progress) back to waiting for frames: it never returned, liveWorkers_
        // stayed 1 and startAtFolder refused every take until Core restarted (2026-11-10). startAtFolder clears it
        // once they are gone.
        if (joinAll)
            stopping_ = false;
    }

    // The safety-stop flush can be cut short by a new record press (ApertarCoreApp::handleCommand, no controller
    // lock): only while this queue is stopping because the safety stop fired. Takes only mutex_ (the queue's own,
    // which stop() does not hold while it waits for the writers). Frames a writer already popped finish; the rest
    // of the queue is discarded and counted in discarded_on_stop. -1 = nothing to abort.
    int64_t abortSafetyFlush()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!stopping_ || !safetyStopFired_ || !bufferbudget::safetyStopState().active.load(std::memory_order_acquire))
            return -1;
        const uint64_t discarded = queue_.size();
        discardedOnStopFrames_ += discarded;
        queue_.clear();   // the raw buffers go back to the allocator with the jobs
        queuedBytes_ = 0;
        publishQueueLevel();   // used = 0 and, stopping_ with an empty queue, the safety flag falls
        bufferbudget::safetyStopState().flushDiscarded.store(discarded, std::memory_order_release);
        cv_.notify_all();      // idle writers see an empty queue + stopping_ and exit
        return static_cast<int64_t>(discarded);
    }

    void registerFlushAbort()
    {
        std::lock_guard<std::mutex> lock(bufferbudget::flushAbortMutex());
        bufferbudget::flushAbortFunction() = [this] { return abortSafetyFlush(); };
    }

    void unregisterFlushAbort()
    {
        std::lock_guard<std::mutex> lock(bufferbudget::flushAbortMutex());
        bufferbudget::flushAbortFunction() = nullptr;
    }

    bool active() const
    {
        return active_.load(std::memory_order_acquire);
    }

    Stats stats() const
    {
        Stats out;
        out.enqueued = enqueuedFrames_.load(std::memory_order_relaxed);
        out.written = writtenFrames_.load(std::memory_order_relaxed);
        out.writeFailures = writeFailures_.load(std::memory_order_relaxed);
        out.skippedAfterFailure = skippedAfterFailure_.load(std::memory_order_relaxed);
        out.maxQueueDepth = maxQueuedFrames_;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            out.droppedQueueFull = droppedFrames_;
            out.discardedOnStop = discardedOnStopFrames_;
            out.discardedOnFailure = discardedOnFailureFrames_;
            out.currentQueueDepth = queue_.size();
            out.peakQueueDepth = maxObservedQueueDepth_;
            out.ramMode = ramMode_;
            out.peakQueueBytes = maxObservedQueueBytes_;
            out.queueBudgetBytes = queueBudgetBytes_;
        }
        return out;
    }

    std::string error() const { return failure_.message(); }
    MediaFault fault() const { return fault_.load(std::memory_order_acquire); }
    void setPrerollTake(bool preroll) { prerollTake_.store(preroll, std::memory_order_release); }
    // The medium the next take writes to; set before start so workers, queue depth
    // and direct I/O follow it. Logged in the clip line.
    void setMediaProfile(const MediaProfile &profile) { mediaProfile_ = profile; }
    // Bytes of one copied frame of the configured stream; sizes the "ram" budget (0 = unknown: frames mode).
    void setFrameBytesHint(uint64_t bytes) { frameBytesHint_ = bytes; }
    const MediaProfile &mediaProfile() const { return mediaProfile_; }
    // Clip folder of the take; read after stop() for the ramp log (T31).
    const std::string &folderPathString() const { return folderPathString_; }

    // countOnly: number frames 0, 1, 2, ... regardless of elapsed time. A ramping
    // take (T31) has no single rate to turn elapsed time into an index with.
    uint64_t nextFrameIndex(int64_t timestampUs, bool countOnly = false)
    {
        if (firstFrameTimestampUs_ == 0) firstFrameTimestampUs_ = timestampUs;
        const uint64_t timeIndex = (!countOnly && timestampUs > firstFrameTimestampUs_)
            ? uint64_t(std::llround((timestampUs - firstFrameTimestampUs_) * settings_.fps / 1000000)) : 0;
        const auto count = frameIndex_.load(std::memory_order_relaxed);
        const auto index = std::max(count, timeIndex);
        // The time index ran ahead of the count: this frame's number skips (index - count) numbers. After a lost frame
        // that is right (the capture-gap line says so too); without one it is a late timestamp, and the clip has a
        // numbering gap but no lost picture (SSD night 2, 2026-11-09: one such gap with every counter at 0). Logged so
        // the next one can be told apart: dt is this frame's distance from the previous one.
        if (index > count && count > 0) {
            const uint64_t jumps = indexJumps_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (jumps <= 5 || (jumps % 30) == 0)
                std::cerr << "ApertarCore frame index jump: frame=" << index << " count=" << count
                          << " skipped=" << (index - count)
                          << " dt_us=" << (timestampUs - lastFrameTimestampUs_)
                          << " since_first_us=" << (timestampUs - firstFrameTimestampUs_)
                          << " total=" << jumps << "\n";
        }
        lastFrameTimestampUs_ = timestampUs;
        frameIndex_.store(index + 1, std::memory_order_relaxed);
        return index;
    }

    // A thread counted in liveWorkers_ until it returns (see stop()).
    template <typename Fn>
    void spawnWorker(Fn fn)
    {
        liveWorkers_.fetch_add(1, std::memory_order_acq_rel);
        workers_.emplace_back([this, fn] {
            struct Exit {
                DngRecordingQueue *queue;
                ~Exit()
                {
                    // Notify under the lock: ~DngRecordingQueue may free the cv
                    // as soon as it sees 0.
                    std::lock_guard<std::mutex> lock(queue->exitMutex_);
                    queue->liveWorkers_.fetch_sub(1, std::memory_order_acq_rel);
                    queue->exitCv_.notify_all();
                }
            } exit{this};
            fn();
        });
    }

    // Start the kernel writing this frame to the card now, without waiting for it
    // (SYNC_FILE_RANGE_WRITE is asynchronous). The data then leaves the page cache
    // one file at a time, so the once-a-second syncfs is left with the directory
    // entries instead of a second's worth of frames in one burst, which cost
    // capture frames (C0001, 2026-10-26). APERTAR_DNG_WRITEBACK=0 turns it off.
    static bool startWritebackPerFrame()
    {
        // env > media tuning file > on; fixed for the life of the process (a change needs a Core restart).
        static const bool enabled = boolEnvValue("APERTAR_DNG_WRITEBACK", mediaTuneForConfiguredRoot().writeback.value_or(true));
        return enabled;
    }

    static void startWriteback(const std::string &path)
    {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return;
        ::sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WRITE);
        ::close(fd);
    }

    // Files written since the last sync tick. A DNG's size and first cluster sit
    // in its exFAT directory entry, which only its own fsync (or the kernel's
    // inode writeback, up to 30 s later) puts on the card: with the folder fsync
    // alone a pulled take kept its file names at 0 bytes (C0010, 2026-10-26).
    void noteWrittenFile(const std::string &path)
    {
        if (mediaDirFd_ < 0)
            return;
        std::lock_guard<std::mutex> lock(writtenFilesMutex_);
        writtenFiles_.push_back(path);
    }

    void syncLoop(int dirFd, std::chrono::milliseconds interval)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!cv_.wait_for(lock, interval, [this] { return stopping_; })) {
            lock.unlock();
            std::vector<std::string> files;
            {
                std::lock_guard<std::mutex> filesLock(writtenFilesMutex_);
                files.swap(writtenFiles_);
            }
            if (recordingFormat_ == RecordingFormat::Mlv)
                files.push_back(mlvPathString_);
            for (const std::string &path : files) {
                if (mediumGone_.load(std::memory_order_acquire))
                    break;
                const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
                if (fd >= 0) {
                    ::fsync(fd);
                    // APERTAR_DNG_DONTNEED=sync: the pages are clean now, so this call frees them without
                    // the cross-CPU drain the writer's call pays on dirty pages.
                    if (dngPageCacheDrop() == DngPageCacheDrop::Sync)
                        ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
                    ::close(fd);
                }
            }
            // A split clip: each part folder that received files holds their directory entries (names, sizes,
            // first clusters), so it is fsynced as the clip folder is; the clip folder still holds the part folders.
            if (framesPerFolder_ > 0) {
                std::vector<std::string> partDirs;
                for (const std::string &path : files) {
                    const std::string parent = path.substr(0, path.rfind('/'));
                    if (parent != folderPathString_ && std::find(partDirs.begin(), partDirs.end(), parent) == partDirs.end())
                        partDirs.push_back(parent);
                }
                for (const std::string &partDir : partDirs) {
                    if (mediumGone_.load(std::memory_order_acquire))
                        break;
                    const int partFd = ::open(partDir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                    if (partFd >= 0) {
                        ::fsync(partFd);
                        ::close(partFd);
                    }
                }
            }
            if (!mediumGone_.load(std::memory_order_acquire))
                ::fsync(dirFd);
            lock.lock();
        }
    }

    // After a normal stop (and the WAV): the take is on the card when this
    // returns. Not on a dead medium, where it would block.
    void syncToMedium()
    {
        if (mediumGone_.load(std::memory_order_acquire) || folderPathString_.empty())
            return;
        const int fd = ::open(folderPathString_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0)
            return;
        const auto started = std::chrono::steady_clock::now();
        // The secondary shares the medium with the primary's take: syncfs would wait for the primary's pages too
        // (design 3.3, C-new3). It fsyncs its own files instead: those the sync loop has not reached, the part
        // folders and the clip folder. The primary's behaviour is unchanged.
        bool secondary = false;
        {
            auto &selection = cameraSelection();
            std::lock_guard<std::mutex> selectionLock(selection.mutex);
            secondary = cameraIsSecondary(selection.value);
        }
        int result = 0;
        if (secondary) {
            std::vector<std::string> files;
            {
                std::lock_guard<std::mutex> filesLock(writtenFilesMutex_);
                files.swap(writtenFiles_);
            }
            if (recordingFormat_ == RecordingFormat::Mlv)
                files.push_back(mlvPathString_);
            std::vector<std::string> dirs;
            for (const std::string &path : files) {
                const int fileFd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
                if (fileFd >= 0) {
                    if (::fsync(fileFd) != 0)
                        result = -1;
                    ::close(fileFd);
                }
                const std::string parent = path.substr(0, path.rfind('/'));
                if (framesPerFolder_ > 0 && parent != folderPathString_ &&
                    std::find(dirs.begin(), dirs.end(), parent) == dirs.end())
                    dirs.push_back(parent);
            }
            for (const std::string &dir : dirs) {
                const int dirFd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                if (dirFd >= 0) {
                    ::fsync(dirFd);
                    ::close(dirFd);
                }
            }
            if (::fsync(fd) != 0)
                result = -1;
        } else {
            result = ::syncfs(fd);
        }
        const int savedErrno = errno;
        ::close(fd);
        std::cerr << "ApertarCore recording stop: " << (secondary ? "fsynced the take's files in " : "synced to the medium in ")
                  << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
                  << " ms" << (result != 0 ? std::string(" (failed: ") + std::strerror(savedErrno) + ")" : std::string()) << "\n";
    }

    bool hasCapacityForFrame(uint64_t frameIndex)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (stopping_ || !active() || workers_.empty()) {
            // After a latched failure the completion thread keeps offering frames;
            // count them so the stop line says how much of the take never reached disk.
            if (failed_.load(std::memory_order_acquire))
                skippedAfterFailure_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (ramMode_ ? queueHasRoomForBytes(frameBytesHint_) : queue_.size() < maxQueuedFrames_)
            return true;

        ++droppedFrames_;
        if (dropWarning_) dropWarning_->markDropped();
        if (droppedFrames_ == 1 || (droppedFrames_ % 30) == 0) {
            std::cerr << "ApertarCore drop[queue-full]: frame="
                      << frameIndex
                      << " dropped_total=" << droppedFrames_
                      << " queue=" << queue_.size() << "/" << maxQueuedFrames_ << ramQueueText()
                      << "\n";
        }
        // A full queue and no frame written for the stall time: the writers are
        // stuck in the kernel (a pulled or hung medium the probe has not seen).
        const int64_t stalledMs = msSinceWriteProgress();
        lock.unlock();
        if (stalledMs > writeStallLimitMs()) {
            std::cerr << "ApertarCore recording: no frame written for " << stalledMs
                      << " ms with the queue full, treating the medium as gone\n";
            failRecording("Media stopped responding: nothing was written for " +
                          std::to_string(stalledMs / 1000) + " s.", MediaFault::Removed);
        }
        return false;
    }

    void markWriteProgress()
    {
        lastWriteProgressNs_.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                                   std::memory_order_release);
    }

    int64_t msSinceWriteProgress() const
    {
        const int64_t now = std::chrono::steady_clock::now().time_since_epoch().count();
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::duration(
            now - lastWriteProgressNs_.load(std::memory_order_acquire))).count();
    }

    static int64_t writeStallLimitMs()
    {
        return unsignedEnvValue("APERTAR_WRITE_STALL_MS", 5000, 1000, 600000);
    }

    std::vector<uint8_t> acquireRawBuffer(size_t size)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            expectedRawBufferSize_ = size;
            auto reusable = std::min_element(rawPool_.begin(), rawPool_.end(), [size](const std::vector<uint8_t> &lhs,
                                                                                       const std::vector<uint8_t> &rhs) {
                const bool lhsFits = lhs.capacity() >= size;
                const bool rhsFits = rhs.capacity() >= size;
                if (lhsFits != rhsFits)
                    return lhsFits;
                return lhs.capacity() < rhs.capacity();
            });
            if (reusable != rawPool_.end() && reusable->capacity() >= size) {
                std::vector<uint8_t> buffer = std::move(*reusable);
                rawPool_.erase(reusable);
                pooledRawBytes_ = pooledRawBytes_ > buffer.capacity()
                    ? (pooledRawBytes_ - buffer.capacity())
                    : 0;
                buffer.resize(size);
                return buffer;
            }
        }
        // A pool miss allocates without the lock: libcamera's completion thread takes mutex_ for every frame
        // (hasCapacityForFrame), and a 16.6 MB zero-fill under it held that thread up (kb dng-chain, R3/R7).
        return std::vector<uint8_t>(size);
    }

    // APERTAR_RAW_POOL_WARM=0 restores the old pool rule for the A/B: no copies allocated before the take
    // starts, and at most workers + 2 pooled copies while it runs (a deep queue then frees and allocates
    // 16.6 MB vectors frame after frame).
    static bool rawPoolWarmEnabled()
    {
        static const bool enabled = boolEnvValue("APERTAR_RAW_POOL_WARM", true);
        return enabled;
    }

    // The first take after a (re)configure found the pool empty. Allocate the idle pool before the writers
    // start, outside the lock, so the copy worker never allocates its first copies with mutex_ held.
    void warmRawPool()
    {
        if (!rawPoolWarmEnabled())
            return;
        const size_t frameBytes = static_cast<size_t>(frameBytesHint_);
        if (frameBytes == 0)
            return;
        size_t missing = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            expectedRawBufferSize_ = frameBytes;
            size_t fitting = 0;
            for (const std::vector<uint8_t> &buffer : rawPool_)
                if (buffer.capacity() >= frameBytes)
                    ++fitting;
            const size_t want = idleRawPoolSize();
            missing = fitting < want ? want - fitting : 0;
        }
        if (missing == 0)
            return;
        std::vector<std::vector<uint8_t>> fresh;
        fresh.reserve(missing);
        for (size_t i = 0; i < missing; ++i)
            fresh.emplace_back(frameBytes);
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::vector<uint8_t> &buffer : fresh) {
            pooledRawBytes_ += buffer.capacity();
            rawPool_.push_back(std::move(buffer));
        }
    }

    // Between takes the pool keeps the idle number of copies; what a take grew beyond that is freed here.
    void trimRawPoolToIdle()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t keep = idleRawPoolSize();
        while (rawPool_.size() > keep) {
            const size_t capacity = rawPool_.back().capacity();
            pooledRawBytes_ = pooledRawBytes_ > capacity ? pooledRawBytes_ - capacity : 0;
            rawPool_.pop_back();
        }
    }

    // Drop the pooled raw copy buffers. The pool survives takes, so the camera
    // session calls this when it is (re)configured: the frame size may have changed.
    void clearRawPool()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        rawPool_.clear();
        pooledRawBytes_ = 0;
        expectedRawBufferSize_ = 0;
    }

    // A split take: make part_<part> once, on a writer thread, before the first frame of that part is written (several
    // writers may arrive here; the set and the mutex make each folder exactly once, and a writer that finds the part
    // already made waits for its mkdir to finish). Not on the copy side: a mkdir that waits behind queued writes on
    // exFAT over USB held the copy worker for >= 6 frame periods and cost 3 copy-slot drops at frame 40,000 (SSD night 2,
    // 2026-11-09). A writer that waits is absorbed by the queue, and a mkdir stuck on a removed medium is covered by
    // stop()'s bounded wait. A failed mkdir is logged; the open then fails and the take ends as on any write failure.
    void ensurePartFolder(uint64_t part)
    {
        std::lock_guard<std::mutex> partLock(partMutex_);
        if (!partsCreated_.insert(part).second)
            return;
        const std::string path = folderPathString_ + "/" + framepath::partDirName(part);
        if (::mkdir(path.c_str(), 0775) != 0 && errno != EEXIST)
            std::cerr << "ApertarCore recording: could not create " << path << ": " << std::strerror(errno) << "\n";
    }

    bool enqueue(std::vector<uint8_t> rawBytes,
                 RawFrameView frame,
                 CdngEncoder::Metadata metadata)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || workers_.empty())
            return false;
        if (ramMode_ ? !queueHasRoomForBytes(rawBytes.size()) : queue_.size() >= maxQueuedFrames_) {
            ++droppedFrames_;
            if (dropWarning_) dropWarning_->markDropped();
            if (droppedFrames_ == 1 || (droppedFrames_ % 30) == 0) {
                std::cerr << "ApertarCore drop[queue-full]: frame="
                          << metadata.frameIndex
                          << " dropped_total=" << droppedFrames_
                          << " queue=" << queue_.size() << "/" << maxQueuedFrames_ << ramQueueText()
                          << "\n";
            }
            return false;
        }

        const bool mlv = recordingFormat_ == RecordingFormat::Mlv;
        const std::string frameName = mlv
            ? (clipName_ + ".MLV")
            : frameFilename(clipName_, metadata.frameIndex);
        metadata.clipName = clipName_;
        metadata.frameFileName = frameName;
        metadata.reelName = clipName_;
        metadata.compression = mlv ? CdngCompression::Uncompressed : settings_.cdngCompression;
        queuedBytes_ += rawBytes.size();
        queue_.push_back(FrameJob{
            std::move(rawBytes),
            frame,
            std::move(metadata),
            mlv ? mlvPathString_ : framepath::framePath(folderPathString_, frameName, metadata.frameIndex, framesPerFolder_),
        });
        ++enqueuedFrames_;
        maxObservedQueueDepth_ = std::max<uint64_t>(maxObservedQueueDepth_, queue_.size());
        maxObservedQueueBytes_ = std::max<uint64_t>(maxObservedQueueBytes_, queuedBytes_);
        publishQueueLevel();
        cv_.notify_one();
        // Safety stop (mutex_ held, so only a lock-free hook runs here): the buffer is stopPercent_ full, end the
        // take cleanly from ApertarCoreApp's own thread, once per take. Nothing is dropped; every queued frame is written.
        if (!safetyStopFired_ && bufferbudget::safetyStopReached(ramMode_ ? queuedBytes_ : queue_.size(),
                                                                 ramMode_ ? queueBudgetBytes_ : maxQueuedFrames_, stopPercent_)) {
            safetyStopFired_ = true;
            bufferbudget::safetyStopState().flushDiscarded.store(0, std::memory_order_release);
            bufferbudget::safetyStopState().active.store(true, std::memory_order_release);
            if (const auto &hook = bufferbudget::safetyStopHook())
                hook({ramMode_ ? queuedBytes_ : queue_.size(), ramMode_ ? queueBudgetBytes_ : maxQueuedFrames_, stopPercent_, ramMode_});
        }
        return true;
    }

    std::string folderPath() const
    {
        return folderPath_.string();
    }

    // A frame handed over by libcamera's completion thread without copying it.
    // The copy worker syncs the dma-buf, copies, gives the request back to the
    // camera through the release callback, then queues the frame for writing.
    struct PendingCopy {
        libcamera::Request *request = nullptr;
        int syncFd = -1;                 // CPU-cached dma-buf to sync around the read, -1 if none
        const uint8_t *source = nullptr; // first active byte of the mapped camera buffer
        size_t size = 0;                 // active frame bytes
        bool mapCodes12 = false;         // Clear HDR 12-bit cDNG: map samples back to codes
        int64_t frameDurationUs = 0;     // reported with the frame once it is queued for writing
        RawFrameView view;               // data/size are filled by the worker
        CdngEncoder::Metadata metadata;
    };

    // The next take's CineMate Log tables (null = off), adopted by startAtFolder. The tables live until the
    // following take starts: queued frames hold spans into them.
    void setCdngLog(std::shared_ptr<const CdngLogTake> log)
    {
        nextCdngLog_ = std::move(log);
    }

    void setRequestRelease(std::function<void(libcamera::Request *)> release, size_t maxHeldRequests)
    {
        std::lock_guard<std::mutex> lock(copyMutex_);
        releaseRequest_ = std::move(release);
        maxHeldRequests_ = std::max<size_t>(1, maxHeldRequests);
    }

    // Called by the copy worker for each frame the write queue accepted, so the
    // audio end follows the frames that are written, not the frames handed over.
    void setFrameQueued(std::function<void(int64_t timestampUs, int64_t frameDurationUs)> queued)
    {
        std::lock_guard<std::mutex> lock(copyMutex_);
        frameQueued_ = std::move(queued);
    }

    // Completion-thread side. Returns false when the request was not taken: the
    // caller must requeue it itself. Never blocks, never copies.
    bool enqueueCopy(PendingCopy copy)
    {
        std::lock_guard<std::mutex> lock(copyMutex_);
        if (!active_.load(std::memory_order_acquire) || copyThreads_.empty() || !releaseRequest_)
            return false;
        if (heldRequests_ >= maxHeldRequests_) {
            const uint64_t dropped = droppedNoRequestSlot_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (dropWarning_) dropWarning_->markDropped();
            if (dropped == 1 || (dropped % 30) == 0)
                std::cerr << "ApertarCore drop[copy-slot]: frame=" << copy.metadata.frameIndex
                          << " held=" << heldRequests_ << "/" << maxHeldRequests_
                          << " dropped_total=" << dropped << "\n";
            return false;
        }
        ++heldRequests_;
        copyQueue_.push_back(std::move(copy));
        copyCv_.notify_one();
        return true;
    }

private:
    void copyLoop()
    {
        const CdngLogTake *const log = cdngLog_.get();
        while (true) {
            PendingCopy copy;
            {
                std::unique_lock<std::mutex> lock(copyMutex_);
                copyCv_.wait(lock, [this]() { return copyStopping_ || !copyQueue_.empty(); });
                if (copyQueue_.empty()) {
                    if (copyStopping_)
                        return;
                    continue;
                }
                copy = std::move(copyQueue_.front());
                copyQueue_.pop_front();
            }

            // Log from a PiSP-compressed stream: the compressed frame lands in this thread's scratch, the
            // decoded one (twice the bytes) in the pool buffer that goes to the writers.
            const bool pispLog = log && log->pisp && !log->copyTable.empty() &&
                copy.view.packing == PixelPacking::PispCompressed1;
            thread_local std::vector<uint8_t> pispScratch;
            const size_t decodedBytes = static_cast<size_t>(copy.view.width) * 2u * copy.view.height;
            if (pispLog)
                pispScratch.resize(copy.size);
            std::vector<uint8_t> rawCopy = acquireRawBuffer(pispLog ? decodedBytes : copy.size);
            uint8_t *const rawData = rawCopy.data();
            uint8_t *const landing = pispLog ? pispScratch.data() : rawData;
            const bool copied = copy.syncFd < 0 || dmabufCpuSync(copy.syncFd, true);
            if (copied) {
                std::memcpy(landing, copy.source, copy.size);
                if (copy.syncFd >= 0)
                    dmabufCpuSync(copy.syncFd, false);
            }
            // The camera buffer is free from here on; everything below works on the copy.
            releaseHeldRequest(copy.request);
            if (!copied) {
                recycleRawBuffer(std::move(rawCopy));
                if (dropWarning_) dropWarning_->markDropped();
                continue;
            }
            if (pispLog) {
                if (!decodePispLogFrame(landing, copy.size, copy.view.width, copy.view.height, copy.view.stride,
                                        rawData, log->copyTable.data())) {
                    recycleRawBuffer(std::move(rawCopy));
                    if (dropWarning_) dropWarning_->markDropped();
                    continue;
                }
                copy.size = decodedBytes;
                copy.view.packing = PixelPacking::Unpacked;
                copy.view.unpackedBytesPerSample = 2u;
                copy.view.stride = copy.view.width * 2u;
                copy.view.bitDepth = static_cast<RawBitDepth>(log->params.targetBits);
                copy.metadata.linearizationTable = std::span<const uint16_t>(log->tables.inverse);
                copy.metadata.hasBlackLevels = true;
                std::fill(std::begin(copy.metadata.blackLevels), std::end(copy.metadata.blackLevels),
                          static_cast<float>(log->params.blackLevel));
                copy.metadata.blackLevelsOnContainerScale = true;
            } else if (log && !log->copyTable.empty() && copy.view.packing == PixelPacking::Unpacked &&
                copy.view.unpackedBytesPerSample == 2u && copy.view.bitDepth == log->viewDepth &&
                copy.mapCodes12 == log->codes12) {
                // On the copy, never the camera buffer. One table lookup per sample replaces
                // compressClearHdrFrame for Clear HDR 12-bit, and the packers then store the stored depth.
                applyCdngLogFrame(rawData, copy.size, copy.view.width, copy.view.height, copy.view.stride,
                                  log->copyTable.data());
                copy.view.bitDepth = static_cast<RawBitDepth>(log->params.targetBits);
                // The tags are in the linearised domain: the table decodes to it, black stays linear.
                copy.metadata.linearizationTable = std::span<const uint16_t>(log->tables.inverse);
                copy.metadata.hasBlackLevels = true;
                std::fill(std::begin(copy.metadata.blackLevels), std::end(copy.metadata.blackLevels),
                          static_cast<float>(log->params.blackLevel));
                copy.metadata.blackLevelsOnContainerScale = true;
            } else if (copy.mapCodes12) {
                compressClearHdrFrame(rawData, copy.size, copy.view.width, copy.view.height, copy.view.stride);
            }
            copy.view.data = rawData;
            copy.view.size = copy.size;
            if (!enqueue(std::move(rawCopy), copy.view, std::move(copy.metadata)))
                continue;
            std::function<void(int64_t, int64_t)> queued;
            {
                std::lock_guard<std::mutex> lock(copyMutex_);
                queued = frameQueued_;
            }
            if (queued)
                queued(copy.view.timestampUs, copy.frameDurationUs);
        }
    }

    void releaseHeldRequest(libcamera::Request *request)
    {
        std::function<void(libcamera::Request *)> release;
        {
            std::lock_guard<std::mutex> lock(copyMutex_);
            if (heldRequests_ > 0)
                --heldRequests_;
            release = releaseRequest_;
        }
        if (release && request)
            release(request);
    }

    void stopCopyWorkers()
    {
        {
            std::lock_guard<std::mutex> lock(copyMutex_);
            copyStopping_ = true;
        }
        copyCv_.notify_all();
        for (std::thread &worker : copyThreads_) {
            if (worker.joinable())
                worker.join();
        }
        copyThreads_.clear();
        // Frames still waiting for a copy are lost with the take; their requests go back.
        std::deque<PendingCopy> leftover;
        {
            std::lock_guard<std::mutex> lock(copyMutex_);
            leftover.swap(copyQueue_);
        }
        for (PendingCopy &copy : leftover)
            releaseHeldRequest(copy.request);
    }

    struct FrameJob {
        std::vector<uint8_t> rawBytes;
        RawFrameView frame;
        CdngEncoder::Metadata metadata;
        std::string path;
    };

    static std::filesystem::path allocateClipFolder(const std::string &mediaRoot,
                                                    RecordingFormat format)
    {
        CaptureSettings settings;
        settings.recordingFormat = format;
        return allocateClipFolder(mediaRoot, settings);
    }

    // `sensor` is the {sensor} token (the session knows it; the DngRecordingQueue does not).
    static std::filesystem::path allocateClipFolder(const std::string &mediaRoot,
                                                    const CaptureSettings &settings,
                                                    const std::string &sensor = std::string())
    {
        // The template decides the name (default {format}_{date}_{clip} = cDNG_26-10-28_C0001, as always);
        // the number is the lowest C#### not used yet that day (src/util/ClipName.hpp nextClipNumber).
        const std::filesystem::path root = mediaRootPath(mediaRoot);
        return root / nextClipFolderName(root, settings, sensor, std::chrono::system_clock::now());
    }

    static std::string frameFilename(const std::string &clipName, uint64_t frameIndex)
    {
        std::ostringstream out;
        if (!clipName.empty())
            out << clipName << "_";
        out << std::setw(9) << std::setfill('0') << frameIndex << ".dng";
        return out.str();
    }

    void workerLoop()
    {
        if (recordingFormat_ == RecordingFormat::Mlv) {
            mlvWorkerLoop();
            return;
        }

        dngWorkerLoop();
    }

    void dngWorkerLoop()
    {
#if defined(__linux__)
        // Lossy workers must leave the camera-completion thread scheduling
        // headroom. Lossless retains its separately measured normal priority.
        if ((settings_.recordingFormat == RecordingFormat::Cdng &&
             settings_.cdngCompression == CdngCompression::LosslessJpeg) ||
            settings_.recordingFormat == RecordingFormat::LossyDng) {
            const unsigned defaultNice = settings_.recordingFormat == RecordingFormat::LossyDng ? 5u : 0u;
            const int workerNice = static_cast<int>(unsignedEnvValue("APERTAR_CDNG_WORKER_NICE", defaultNice, 0, 19));
            if (workerNice > 0)
                (void)::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), workerNice);
        }
#endif
        CdngEncoder encoder;
        std::unique_ptr<LossyDngEncoder> lossyEncoder;
        if (settings_.recordingFormat == RecordingFormat::LossyDng)
            lossyEncoder = std::make_unique<LossyDngEncoder>(settings_.lossyDngRatio);
        if (lossyEncoder && cdngLog_)
            lossyEncoder->setCdngLog(&cdngLog_->params, &cdngLog_->tables);

        while (true) {
            FrameJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() {
                    return stopping_ || !queue_.empty();
                });

                if (queue_.empty()) {
                    if (stopping_)
                        return;
                    continue;
                }

                job = std::move(queue_.front());
                queue_.pop_front();
                queuedBytes_ -= job.rawBytes.size();
                publishQueueLevel();
            }

            job.frame.data = job.rawBytes.data();
            if (framesPerFolder_ > 0)
                ensurePartFolder(framepath::partIndex(job.metadata.frameIndex, framesPerFolder_));
            const bool timeLossless = settings_.recordingFormat == RecordingFormat::Cdng &&
                settings_.cdngCompression == CdngCompression::LosslessJpeg;
            const auto wallStarted = std::chrono::steady_clock::now();
            const uint64_t cpuStartedUs = timeLossless ? currentThreadCpuTimeUs() : 0;
            bool completed = false;
            try {
                if (framesPerFolder_ > 0)
                    ensurePartFolder(framepath::partIndex(job.metadata.frameIndex, framesPerFolder_));
                if (lossyEncoder) {
                    lossyEncoder->writeDngFile(job.path, job.frame, job.metadata);
                    // The lossy writer stores asynchronously and only logged its
                    // failures; surface them here (one frame late) so a dead medium
                    // ends a lossy take like any other.
                    const uint64_t lossyFailures = LossyDngEncoder::diskWriteFailures();
                    if (lossyFailures != lossyFailuresSeen_.exchange(lossyFailures, std::memory_order_acq_rel)) {
                        const int err = LossyDngEncoder::lastDiskWriteErrno();
                        throw std::system_error(err ? err : EIO, std::generic_category(),
                                                "LossyDng background write failed");
                    }
                } else {
                    encoder.writeDngFile(job.path, job.frame, job.metadata);
                    if (startWritebackPerFrame())
                        startWriteback(job.path);
                    noteWrittenFile(job.path);
                }
                completed = true;
                ++writtenFrames_;
                markWriteProgress();
            } catch (const std::exception &e) {
                ++writeFailures_;
                const MediaFault fault = classifyMediaException(e);
                failRecording(mediaFaultMessage(fault, e.what()), fault);
                std::cerr << "ApertarCore DNG write failed for " << job.path << ": " << e.what()
                          << " fault=" << mediaFaultName(fault) << " errno=" << errnoFromException(e) << "\n";
            }
            if (timeLossless) {
                if (completed)
                    recordLosslessPhases(encoder.lastPerformanceStats());
                const uint64_t wallUs = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - wallStarted).count());
                const uint64_t cpuFinishedUs = currentThreadCpuTimeUs();
                recordLosslessTiming(wallUs,
                                     cpuFinishedUs >= cpuStartedUs ? cpuFinishedUs - cpuStartedUs : 0);
            }

            recycleRawBuffer(std::move(job.rawBytes));
        }
    }

    void recordLosslessPhases(const CdngEncoder::PerformanceStats &stats)
    {
        losslessEncodeWallUs_.fetch_add(stats.losslessEncodeWallUs, std::memory_order_relaxed);
        losslessDecodeWallUs_.fetch_add(stats.losslessDecodeWallUs, std::memory_order_relaxed);
        losslessEntropyWallUs_.fetch_add(stats.losslessEntropyWallUs, std::memory_order_relaxed);
        losslessPayloadWriteWallUs_.fetch_add(stats.losslessPayloadWriteWallUs, std::memory_order_relaxed);
        losslessContainerWallUs_.fetch_add(stats.losslessContainerWallUs, std::memory_order_relaxed);
        losslessPayloadBytes_.fetch_add(stats.losslessPayloadBytes, std::memory_order_relaxed);
        losslessProfiledSourceRows_.fetch_add(
            stats.losslessProfiledSourceRows, std::memory_order_relaxed);
        losslessTileWrites_.fetch_add(stats.losslessTileWrites, std::memory_order_relaxed);
    }

    static uint64_t currentThreadCpuTimeUs()
    {
#if defined(__linux__)
        timespec value{};
        if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0) {
            return static_cast<uint64_t>(value.tv_sec) * 1000000ull
                + static_cast<uint64_t>(value.tv_nsec) / 1000ull;
        }
#endif
        return 0;
    }

    void recordLosslessTiming(uint64_t wallUs, uint64_t cpuUs)
    {
        losslessTimedJobs_.fetch_add(1, std::memory_order_relaxed);
        losslessWorkerWallUs_.fetch_add(wallUs, std::memory_order_relaxed);
        losslessWorkerCpuUs_.fetch_add(cpuUs, std::memory_order_relaxed);
        uint64_t currentMax = losslessMaxWorkerWallUs_.load(std::memory_order_relaxed);
        while (currentMax < wallUs &&
               !losslessMaxWorkerWallUs_.compare_exchange_weak(
                   currentMax, wallUs, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    }

    void mlvWorkerLoop()
    {
        MlvEncoder encoder;

        while (true) {
            FrameJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() {
                    return stopping_ || !queue_.empty();
                });

                if (queue_.empty()) {
                    if (stopping_) {
                        // On a dead medium the destructor's header patch (seek +
                        // write) must not run; abandon() closes the fd and keeps
                        // the frame count the header had at open.
                        if (mediumGone_.load(std::memory_order_acquire))
                            encoder.abandon();
                        return;
                    }
                    continue;
                }

                job = std::move(queue_.front());
                queue_.pop_front();
                queuedBytes_ -= job.rawBytes.size();
                publishQueueLevel();
            }

            job.frame.data = job.rawBytes.data();
            try {
                std::string mlvError;
                if (!encoder.isOpen() &&
                    !encoder.open(job.path, settings_, job.frame, job.metadata, &mlvError)) {
                    if (encoder.lastErrno() != 0)
                        throw std::system_error(encoder.lastErrno(), std::generic_category(),
                                                mlvError.empty() ? "failed to open MLV file" : mlvError);
                    throw std::runtime_error(mlvError.empty() ? "failed to open MLV file" : mlvError);
                }

                if (!encoder.writeFrame(job.frame, job.metadata, &mlvError)) {
                    // writeFrame reports text; the errno it saw decides the class.
                    if (encoder.lastErrno() != 0)
                        throw std::system_error(encoder.lastErrno(), std::generic_category(),
                                                mlvError.empty() ? "failed to write MLV frame" : mlvError);
                    throw std::runtime_error(mlvError.empty() ? "failed to write MLV frame" : mlvError);
                }
                ++writtenFrames_;
                markWriteProgress();
            } catch (const std::exception &e) {
                ++writeFailures_;
                const MediaFault fault = classifyMediaException(e);
                failRecording(mediaFaultMessage(fault, e.what()), fault);
                std::cerr << "ApertarCore MLV write failed for " << job.path << ": " << e.what()
                          << " fault=" << mediaFaultName(fault) << " errno=" << errnoFromException(e) << "\n";
            }

            recycleRawBuffer(std::move(job.rawBytes));
        }
    }

    // First failure wins (message and class), like RecordingFailure itself. The
    // queued frames are lost with the take: count them, they are neither written
    // nor write failures. A removal also marks the medium gone so stop() and the
    // MLV worker skip everything that would touch it.
    void failRecording(const std::string &error, MediaFault fault = MediaFault::Other)
    {
        failure_.set(error);
        MediaFault expected = MediaFault::None;
        fault_.compare_exchange_strong(expected, fault, std::memory_order_acq_rel);
        if (mediaFaultMeansGone(fault))
            mediumGone_.store(true, std::memory_order_release);
        failed_.store(true, std::memory_order_release);
        active_.store(false, std::memory_order_release);
        frameBufferGauge().active.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            discardedOnFailureFrames_ += queue_.size();
            queue_.clear();
            queuedBytes_ = 0;
            frameBufferGauge().used.store(0, std::memory_order_relaxed);
            bufferbudget::safetyStopState().active.store(false, std::memory_order_release);
        }
        cv_.notify_all();
    }

    void recycleRawBuffer(std::vector<uint8_t> buffer)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t capacity = buffer.capacity();
        if (capacity == 0)
            return;

        const size_t expectedSize = expectedRawBufferSize_;
        const size_t maxRetainedBuffers = preferredRawPoolSize();
        const size_t maxRetainedBytes = expectedSize > 0 && maxRetainedBuffers <= 4096u ? expectedSize * maxRetainedBuffers : 0;
        const size_t oversizeThreshold = expectedSize > 0 ? expectedSize + (expectedSize / 2) : 0;

        if ((expectedSize > 0 && capacity > oversizeThreshold)
            || rawPool_.size() >= maxRetainedBuffers
            || (maxRetainedBytes > 0 && (pooledRawBytes_ + capacity) > maxRetainedBytes)
            || (ramMode_ && queuedBytes_ + pooledRawBytes_ + capacity > queueBudgetBytes_)) {
            return;
        }

        pooledRawBytes_ += capacity;
        rawPool_.push_back(std::move(buffer));
    }

    // The "ram" queue limit in bytes (mutex_ held). queuedBytes_ is exact: + on push, - on pop, 0 on clear.
    bool queueHasRoomForBytes(uint64_t bytes) const
    {
        return bytes <= queueBudgetBytes_ && queuedBytes_ <= queueBudgetBytes_ - bytes;
    }

    // " bytes=used/budget MiB" for the drop lines in "ram" mode; empty (the old line) in "frames" mode.
    std::string ramQueueText() const
    {
        if (!ramMode_)
            return {};
        return " bytes=" + std::to_string(queuedBytes_ / bufferbudget::kMiB) + "/" +
            std::to_string(queueBudgetBytes_ / bufferbudget::kMiB) + " MiB";
    }

    // mutex_ held: the live gauge in the unit of the active mode (frames, or bytes in "ram").
    void publishQueueLevel()
    {
        frameBufferGauge().used.store(ramMode_ ? queuedBytes_ : queue_.size(), std::memory_order_relaxed);
        // After a safety stop the flag falls the moment the queue is empty (the stop is draining: stopping_).
        if (safetyStopFired_ && stopping_ && queue_.empty())
            bufferbudget::safetyStopState().active.store(false, std::memory_order_release);
    }

    // APERTAR_CDNG_BUFFER=frames|ram, or buffer= in [storage] of the hardware file, once per take (default frames: nothing below runs and nothing is logged).
    // Applies to every format on this queue: cDNG (uncompressed and lossless), Lossy DNG and MLV.
    void planQueueBuffer()
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queuedBytes_ = 0;
        maxObservedQueueBytes_ = 0;
        ramMode_ = false;
        queueBudgetBytes_ = 0;
        // Precedence: the environment variable, then [storage] in the hardware file, then the default (frames).
        const char *const requested = std::getenv("APERTAR_CDNG_BUFFER");
        const bool fromEnv = requested && *requested;
        const bufferbudget::BufferConf conf = loadBufferConf();
        // The safety stop threshold of this take: env, else [storage] buffer_stop_percent, else 90 in ram / off in frames.
        // Published once per take; the latch and the "buffer_safety_stop" flag restart with the take.
        const auto publishStop = [&] {
            if (prerollTake_.load(std::memory_order_acquire)) {   // a storage pre-roll ignores the safety stop; the published threshold stays
                stopPercent_ = 0;
                safetyStopFired_ = false;
                return;
            }
            stopPercent_ = bufferbudget::effectiveStopPercent(
                ramMode_, conf.stopPercent, bufferbudget::parseStopPercent(std::getenv("APERTAR_CDNG_BUFFER_STOP_PERCENT")));
            safetyStopFired_ = false;
            bufferbudget::safetyStopState().stopPercent.store(stopPercent_, std::memory_order_release);
            bufferbudget::safetyStopState().active.store(false, std::memory_order_release);
        };
        publishStop();
        if (fromEnv ? std::string(requested) == "frames" : !conf.ram.value_or(false)) {
            bufferbudget::publishBufferSetting("frames", "");
            return;
        }
        if (fromEnv && std::string(requested) != "ram") {
            std::cerr << "ApertarCore buffer: APERTAR_CDNG_BUFFER=" << requested << " is not frames|ram: using frames\n";
            bufferbudget::publishBufferSetting("frames", std::string("APERTAR_CDNG_BUFFER=") + requested + " is not frames|ram: using frames");
            return;
        }
        BufferPlanInputs in;
        in.memAvailableBytes = bufferbudget::readMemInfoBytes("MemAvailable");
        in.memTotalBytes = bufferbudget::readMemInfoBytes("MemTotal");
        in.frameBytes = frameBytesHint_;
        in.framesModeFrames = maxQueuedFrames_;
        in.fraction = bufferbudget::parseDouble(std::getenv("APERTAR_CDNG_QUEUE_RAM_FRACTION"), conf.fraction.value_or(in.fraction));
        in.floorMb = unsignedEnvValue("APERTAR_CDNG_QUEUE_RAM_FLOOR_MB", conf.floorMb.value_or(512), 0, 1u << 20);
        in.maxFraction = bufferbudget::parseDouble(std::getenv("APERTAR_CDNG_QUEUE_RAM_MAX_FRACTION"), conf.maxFraction.value_or(in.maxFraction));
        const BufferPlan plan = planBuffer(in);
        ramMode_ = plan.ram;
        queueBudgetBytes_ = plan.ram ? plan.budgetBytes : 0;
        publishStop();   // ramMode_ is now known
        bufferbudget::publishBufferSetting("ram", plan.reason);
        std::cerr << "ApertarCore buffer: " << plan.reason << (plan.ram ? (fromEnv ? " source=env" : " source=conf") : "") << "\n";
    }

    // Pooled copies kept between takes (the rule since db17860).
    size_t idleRawPoolSize() const
    {
        return std::min(maxQueuedFrames_, std::max<size_t>(workerCount_ + 2u, 4u));
    }

    // While a take runs: room for every frame the queue and the writers can hold at once, so a copy is never
    // freed and allocated again mid-take (in ram mode the byte budget in recycleRawBuffer is the bound).
    size_t preferredRawPoolSize() const
    {
        if (rawPoolWarmEnabled() && active_.load(std::memory_order_acquire))
            return ramMode_ ? std::numeric_limits<size_t>::max() : maxQueuedFrames_ + workerCount_ + 2u;
        return idleRawPoolSize();
    }

    CaptureSettings settings_{};
    RecordingFormat recordingFormat_ = RecordingFormat::Cdng;
    std::filesystem::path folderPath_;
    std::string folderPathString_;
    std::string mlvPathString_;
    std::string clipName_;
    std::atomic<uint64_t> frameIndex_{0};
    int64_t firstFrameTimestampUs_ = 0;
    int64_t lastFrameTimestampUs_ = 0;   // previous frame's sensor time (nextFrameIndex, the completion thread only)
    std::atomic<uint64_t> indexJumps_{0}; // frames whose time index ran ahead of the count (nextFrameIndex)
    uint64_t droppedFrames_ = 0;
    RecordingDropWarning *dropWarning_ = nullptr;
    uint64_t discardedOnStopFrames_ = 0;
    std::atomic<uint64_t> enqueuedFrames_{0};
    std::atomic<uint64_t> writtenFrames_{0};
    RecordingFailure failure_;
    std::atomic<uint64_t> writeFailures_{0};
    std::atomic<bool> failed_{false};
    std::atomic<MediaFault> fault_{MediaFault::None};
    std::atomic<bool> mediumGone_{false};
    // Writer threads that have not returned yet, including any left behind by a
    // dead-medium stop (see stop()).
    std::atomic<unsigned int> liveWorkers_{0};
    std::atomic<int64_t> lastWriteProgressNs_{0};
    int mediaDirFd_ = -1;   // the clip folder, for the once-a-second sync
    // [storage] frames_per_folder of this take (0 = every frame in the clip folder). Set in startAtFolder before any
    // copy thread runs; never on a storage pre-roll or an MLV take. The part folders are made by the writers
    // (ensurePartFolder, before the frame is written), so stop()'s bounded wait covers a mkdir on a dead medium.
    unsigned framesPerFolder_ = 0;
    bufferbudget::SplitMode splitMode_ = bufferbudget::SplitMode::Off;   // the mode that decided framesPerFolder_ (the clip line)
    std::mutex partMutex_;
    std::unordered_set<uint64_t> partsCreated_;
    std::mutex writtenFilesMutex_;
    std::vector<std::string> writtenFiles_;   // written since the last sync tick   // steady_clock, last frame written (or the take's start)
    std::mutex exitMutex_;
    std::condition_variable exitCv_;
    uint64_t discardedOnFailureFrames_ = 0;
    std::atomic<uint64_t> skippedAfterFailure_{0};
    std::atomic<uint64_t> lossyFailuresSeen_{0};
    MediaProfile mediaProfile_;
    // Copy workers (completion-thread hand-off).
    std::mutex copyMutex_;
    std::condition_variable copyCv_;
    std::deque<PendingCopy> copyQueue_;
    std::shared_ptr<const CdngLogTake> cdngLog_;      // this take's Log, read by the workers
    std::shared_ptr<const CdngLogTake> nextCdngLog_;  // handed over by setCdngLog, adopted at take start
    std::vector<std::thread> copyThreads_;
    bool copyStopping_ = false;
    size_t heldRequests_ = 0;
    size_t maxHeldRequests_ = 1;
    std::function<void(libcamera::Request *)> releaseRequest_;
    std::function<void(int64_t, int64_t)> frameQueued_;
    std::atomic<uint64_t> droppedNoRequestSlot_{0};
    std::atomic<uint64_t> losslessTimedJobs_{0};
    std::atomic<uint64_t> losslessWorkerWallUs_{0};
    std::atomic<uint64_t> losslessWorkerCpuUs_{0};
    std::atomic<uint64_t> losslessMaxWorkerWallUs_{0};
    std::atomic<uint64_t> losslessEncodeWallUs_{0};
    std::atomic<uint64_t> losslessDecodeWallUs_{0};
    std::atomic<uint64_t> losslessEntropyWallUs_{0};
    std::atomic<uint64_t> losslessPayloadWriteWallUs_{0};
    std::atomic<uint64_t> losslessContainerWallUs_{0};
    std::atomic<uint64_t> losslessPayloadBytes_{0};
    std::atomic<uint64_t> losslessProfiledSourceRows_{0};
    std::atomic<uint64_t> losslessTileWrites_{0};
    std::atomic<bool> active_{false};
    uint64_t maxObservedQueueDepth_ = 0;
    size_t pooledRawBytes_ = 0;
    size_t expectedRawBufferSize_ = 0;
    unsigned int workerCount_ = 0;
    size_t maxQueuedFrames_ = 12;
    // "ram" mode (guarded by mutex_): the queue is limited by bytes. Entries are the copies in their container
    // size (16-bit even when Log stores fewer bits), so one entry's bytes are its rawBytes.size().
    bool ramMode_ = false;
    uint64_t queueBudgetBytes_ = 0;
    uint64_t queuedBytes_ = 0;
    std::atomic<bool> prerollTake_{false};   // the storage pre-roll's take: no safety stop (read by planQueueBuffer)
    unsigned stopPercent_ = 0;          // safety stop threshold of this take (0 = off), set by planQueueBuffer
    bool safetyStopFired_ = false;      // the once-per-take latch (guarded by mutex_)
    uint64_t maxObservedQueueBytes_ = 0;
    uint64_t frameBytesHint_ = 0;  // bytes of one copied frame of the configured stream, set before the take

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<FrameJob> queue_;
    std::vector<std::vector<uint8_t>> rawPool_;
    std::vector<std::thread> workers_;
    bool stopping_ = false;
};

class H264PreviewRecorder {
    struct PreviewJob {
        const uint8_t *base = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        std::array<uint32_t, 3> planeOffsets{};
        std::array<uint32_t, 3> planePitches{};
        std::function<void()> release;
        int64_t timestampUs = 0;
    };

    struct EncodeJob {
        std::vector<uint8_t> yuv;
        int64_t timestampUs = 0;
    };

public:
    explicit H264PreviewRecorder(RecordingDropWarning *warning = nullptr) : dropWarning_(warning) {}
    ~H264PreviewRecorder()
    {
        stop();
    }

    void setTimecodeSlot(const TimecodeSlot &slot) { timecodeSlot_ = slot; }

    bool startAtFolder(const std::filesystem::path &folderPath,
                       const CaptureSettings &settings,
                       uint32_t width,
                       uint32_t height,
                       std::string *error,
                       std::function<void(int64_t)> frameWritten = {})
    {
        stop();
        frameWritten_ = std::move(frameWritten);
        freeRunTimecode_ = settings.timecodeMode == TimecodeMode::FreeRun;

        if (width < 2 || height < 2 || (width % 2) != 0 || (height % 2) != 0) {
            setError(error, "H.264 preview recording requires an even-sized YUV preview stream.");
            return false;
        }

        const std::string backendPreference = h264BackendPreference();
        const bool hardware = recordingCapabilities().hardwareH264;
        std::string hardwareDevice;
        if (hardware) {
            if (width > 1920 || height > 1080 || settings.fps > 30.0005) {
                setError(error, "Pi 3/4 hardware H.264 is limited to 1920x1080 at 30 FPS.");
                return false;
            }
            if (backendPreference == "pipe") {
                setError(error, "Pi 3/4 hardware H.264 requires the libav backend. Remove APERTAR_H264_BACKEND=pipe.");
                return false;
            }
            if (const char *encoder = std::getenv("APERTAR_H264_ENCODER"); encoder && *encoder &&
                std::strcmp(encoder, "h264_v4l2m2m") != 0) {
                setError(error, "Pi 3/4 H.264 requires h264_v4l2m2m; remove the APERTAR_H264_ENCODER override.");
                return false;
            }
            hardwareDevice = findRaspberryPiH264Encoder(error);
            if (hardwareDevice.empty()) return false;
        }
#if !APERTARCORE_HAS_LIBAV
        if (hardware || backendPreference == "libav") {
            setError(error, "In-process H.264 recording requires libavcodec/libavformat development libraries at build time.");
            return false;
        }
#endif

        std::error_code ec;
        std::filesystem::create_directories(folderPath, ec);
        if (ec) {
            setError(error, "Could not create H.264 clip folder: " + ec.message());
            return false;
        }

        folderPath_ = folderPath;
        clipName_ = folderPath_.filename().string();
        finalPath_ = folderPath_ / (clipName_ + ".mp4");
        tempPath_ = folderPath_ / (clipName_ + ".mp4.writing");
        width_ = width;
        height_ = height;
        fps_ = settings.fps > 0.0 ? settings.fps : 24.0;
        frameBytes_ = yuv420FrameBytes(width_, height_);
        maxQueuedFrames_ = h264QueueDepth();
        framesQueued_.store(0, std::memory_order_relaxed);
        framesWritten_.store(0, std::memory_order_relaxed);
        droppedFrames_.store(0, std::memory_order_relaxed);
        skippedStoppingFrames_.store(0, std::memory_order_relaxed);
        writeFailures_.store(0, std::memory_order_relaxed);
        failure_.reset();
        peakQueueDepth_.store(0, std::memory_order_relaxed);
        maxCopyMs_.store(0, std::memory_order_relaxed);
        slowCopies_.store(0, std::memory_order_relaxed);
        maxWriteMs_.store(0, std::memory_order_relaxed);
        slowWrites_.store(0, std::memory_order_relaxed);

        std::filesystem::remove(tempPath_, ec);
        ec.clear();
        std::filesystem::remove(finalPath_, ec);

        const std::string sizeArg = std::to_string(width_) + "x" + std::to_string(height_);
        const std::string fpsArg = frameRateArg(fps_);
        const std::string encoder = h264EncoderName();
        const std::string preset = h264PresetName();
        const std::string tune = h264TuneName();
        const std::string crf = h264CrfValue();
        const std::string qp = h264QpValue();
        const std::string threads = h264ThreadCountValue();
        const std::string bitrate = h264BitrateValue();
        const std::string maxrate = h264MaxrateValue();
        const std::string bufsize = h264BufsizeValue();
        const std::string x264Params = h264X264ParamsValue();
        const bool x264Encoder = isX264Encoder(encoder);
        const std::string outputPath = tempPath_.string();
        copyThreadCount_ = h264CopyThreadCount();

        bool startedEncoder = false;
#if APERTARCORE_HAS_LIBAV
        if (backendPreference != "pipe") {
            std::string libavError;
            if (startLibavEncoder(encoder,
                                  preset,
                                  tune,
                                  crf,
                                  qp,
                                  threads,
                                  bitrate,
                                  maxrate,
                                  bufsize,
                                  x264Params,
                                  &libavError)) {
                backend_ = EncoderBackend::Libav;
                startedEncoder = true;
            } else if (hardware || backendPreference == "libav") {
                setError(error, hardware ? "Hardware H.264 could not start: " + libavError + ". CPU encoding was not enabled." : libavError);
                return false;
            } else {
                std::cerr << "ApertarCore H.264 libav backend unavailable: "
                          << libavError
                          << "; falling back to ffmpeg pipe\n";
            }
        }
#endif

        int pipeFds[2] = {-1, -1};
        if (!startedEncoder) {
            const std::string ffmpegPath = findFfmpegPath();
            if (ffmpegPath.empty()) {
                setError(error, "H.264 recording requires ffmpeg. Install ffmpeg or switch back to cDNG/MLV.");
                return false;
            }

            if (::pipe(pipeFds) != 0) {
                setError(error, std::string("Could not create H.264 encoder pipe: ") + std::strerror(errno));
                return false;
            }
            tunePipeSize(pipeFds[1]);

            backend_ = EncoderBackend::Pipe;

            std::vector<std::string> args = {
                ffmpegPath,
                "-hide_banner",
                "-loglevel", "warning",
                "-y",
                "-f", "rawvideo",
                "-pix_fmt", "yuv420p",
                "-s", sizeArg,
                "-r", fpsArg,
                "-i", "pipe:0",
                "-an",
                "-c:v", encoder,
            };

            if (x264Encoder) {
                args.push_back("-preset");
                args.push_back(preset);
                if (!tune.empty()) {
                    args.push_back("-tune");
                    args.push_back(tune);
                }

                if (!threads.empty()) {
                    args.push_back("-threads");
                    args.push_back(threads);
                }

                if (!qp.empty()) {
                    args.push_back("-qp");
                    args.push_back(qp);
                } else if (bitrate.empty()) {
                    args.push_back("-crf");
                    args.push_back(crf);
                } else {
                    args.push_back("-b:v");
                    args.push_back(bitrate);
                }

                if (!maxrate.empty()) {
                    args.push_back("-maxrate");
                    args.push_back(maxrate);
                }
                if (!bufsize.empty()) {
                    args.push_back("-bufsize");
                    args.push_back(bufsize);
                }
                if (!x264Params.empty()) {
                    args.push_back("-x264-params");
                    args.push_back(x264Params);
                }
            } else {
                args.push_back("-b:v");
                args.push_back(bitrate.empty() ? "80M" : bitrate);
            }
            args.insert(args.end(), {
                "-pix_fmt", "yuv420p",
                "-f", "mp4",
                outputPath,
            });

            std::vector<char *> argv;
            argv.reserve(args.size() + 1);
            for (std::string &arg : args)
                argv.push_back(arg.data());
            argv.push_back(nullptr);

            childPid_ = ::fork();
            if (childPid_ == 0) {
                ::close(pipeFds[1]);
                if (::dup2(pipeFds[0], STDIN_FILENO) < 0)
                    _exit(126);
                ::close(pipeFds[0]);

                ::execv(ffmpegPath.c_str(), argv.data());
                _exit(127);
            }

            ::close(pipeFds[0]);
            if (childPid_ < 0) {
                ::close(pipeFds[1]);
                childPid_ = -1;
                setError(error, std::string("Could not start H.264 encoder: ") + std::strerror(errno));
                return false;
            }

            writeFd_ = pipeFds[1];
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = false;
            queue_.clear();
            encodeQueue_.clear();
            copyingDone_ = false;
            framePool_.clear();
        }
        active_.store(true, std::memory_order_release);
        worker_ = std::thread(&H264PreviewRecorder::encoderLoop, this);
        copyWorkers_.clear();
        copyWorkers_.reserve(copyThreadCount_);
        for (unsigned int i = 0; i < copyThreadCount_; ++i)
            copyWorkers_.emplace_back(&H264PreviewRecorder::copyLoop, this);

        std::cerr << "ApertarCore H.264 recording clip: "
                  << finalPath_.string()
                  << " preview=" << sizeArg
                  << " fps=" << fpsArg
                  << " backend=" << (backend_ == EncoderBackend::Libav ? "libav" : "ffmpeg-pipe")
                  << " encoder=" << encoder
                  << (hardwareDevice.empty() ? "" : " device=" + hardwareDevice)
                  << " input=staged-yuv"
                  << " copy_threads=" << copyThreadCount_
                  << (tune.empty() ? " tune=none" : (" tune=" + tune))
                  << (threads.empty() ? " threads=auto" : (" threads=" + threads))
                  << " queue=" << maxQueuedFrames_;
        if (x264Encoder) {
            if (!qp.empty())
                std::cerr << " qp=" << qp;
            else
                std::cerr << (bitrate.empty() ? (" crf=" + crf) : (" bitrate=" + bitrate));
        }
        else
            std::cerr << " bitrate=" << (bitrate.empty() ? "80M" : bitrate);
        if (!maxrate.empty())
            std::cerr << " maxrate=" << maxrate;
        if (!bufsize.empty())
            std::cerr << " bufsize=" << bufsize;
        std::cerr << "\n";
        return true;
    }

    void stop()
    {
        stopInternal(true);
    }

    void stopAsync()
    {
        stopInternal(false);
    }

    std::string error() const { return failure_.message(); }
    bool finalizing() const { return finalizing_.load(std::memory_order_acquire); }
    // Set before stop() when the medium is gone: finalizeStop() then leaves the
    // .mp4.writing file where it is instead of renaming or copying on a dead mount.
    void setMediumDead(bool dead) { mediumDead_.store(dead, std::memory_order_release); }

    bool active() const
    {
        return active_.load(std::memory_order_acquire);
    }

    bool timestamped() const { return backend_ == EncoderBackend::Libav; }

    bool enqueueFrame(const uint8_t *base,
                      uint32_t width,
                      uint32_t height,
                      const uint32_t planeOffsets[3],
                      const uint32_t planePitches[3],
                      int64_t timestampUs,
                      std::function<void()> releaseCallback = {})
    {
        if (!active() || !base || !planeOffsets || !planePitches)
            return false;
        if (width != width_ || height != height_)
            return false;

        PreviewJob job;
        job.base = base;
        job.width = width;
        job.height = height;
        std::copy(planeOffsets, planeOffsets + 3, job.planeOffsets.begin());
        std::copy(planePitches, planePitches + 3, job.planePitches.begin());
        job.release = std::move(releaseCallback);
        job.timestampUs = timestampUs;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_) {
                const uint64_t skipped = skippedStoppingFrames_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (skipped == 1 || (skipped % 30) == 0) {
                    std::cerr << "ApertarCore H.264 skip[stopping]: total="
                              << skipped << "\n";
                }
                return false;
            }
            const size_t pendingFrames = queue_.size() + encodeQueue_.size();
            if (pendingFrames >= maxQueuedFrames_) {
                const uint64_t dropped = droppedFrames_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (dropWarning_) dropWarning_->markDropped();
                if (dropped == 1 || (dropped % 30) == 0) {
                    std::cerr << "ApertarCore H.264 drop[queue-full]: total="
                              << dropped << "\n";
                }
                return false;
            }
            queue_.push_back(std::move(job));
            updateAtomicMax(peakQueueDepth_, static_cast<uint64_t>(pendingFrames + 1));
            framesQueued_.fetch_add(1, std::memory_order_relaxed);
        }
        cv_.notify_one();
        return true;
    }

private:
    enum class EncoderBackend {
        Pipe,
        Libav,
    };

    static size_t yuv420FrameBytes(uint32_t width, uint32_t height)
    {
        const size_t yBytes = static_cast<size_t>(width) * height;
        const size_t uvBytes = static_cast<size_t>(width / 2u) * (height / 2u);
        return yBytes + (uvBytes * 2u);
    }

    static void setError(std::string *error, const std::string &message)
    {
        if (error)
            *error = message;
    }

    static std::string findFfmpegPath()
    {
        static const char *paths[] = {
            "/usr/bin/ffmpeg",
            "/bin/ffmpeg",
            "/usr/local/bin/ffmpeg",
        };
        for (const char *path : paths) {
            if (::access(path, X_OK) == 0)
                return path;
        }
        return {};
    }

    static std::string frameRateArg(double fps)
    {
        std::ostringstream out;
        out << std::fixed << std::setprecision(3) << std::max(1.0, fps);
        return out.str();
    }

    static std::string h264EncoderName()
    {
        if (recordingCapabilities().hardwareH264)
            return "h264_v4l2m2m";
        if (const char *value = std::getenv("APERTAR_H264_ENCODER"); value && *value)
            return value;
        return "libx264";
    }

    static std::string h264PresetName()
    {
        if (const char *value = std::getenv("APERTAR_H264_PRESET"); value && *value)
            return value;
        return "ultrafast";
    }

    static std::string h264TuneName()
    {
        if (const char *value = std::getenv("APERTAR_H264_TUNE"); value && *value) {
            std::string normalized;
            for (const char ch : std::string(value))
                normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            if (normalized == "none" ||
                normalized == "off" ||
                normalized == "false" ||
                normalized == "0")
                return {};
            return value;
        }
        return "zerolatency";
    }

    static std::string h264CrfValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_CRF"); value && *value)
            return value;
        return "18";
    }

    static std::string h264QpValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_QP"); value && *value)
            return value;
        return {};
    }

    static std::string h264BitrateValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_BITRATE"); value && *value)
            return value;
        return recordingCapabilities().hardwareH264 ? "20M" : "";
    }

    static std::string h264MaxrateValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_MAXRATE"); value && *value)
            return value;
        return {};
    }

    static std::string h264BufsizeValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_BUFSIZE"); value && *value)
            return value;
        return {};
    }

    static std::string h264X264ParamsValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_X264_PARAMS"); value && *value)
            return value;
        return {};
    }

    static std::string h264BackendPreference()
    {
        std::string normalized = "auto";
        if (const char *value = std::getenv("APERTAR_H264_BACKEND"); value && *value)
            normalized = value;

        for (char &ch : normalized)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));

        if (normalized == "libav" ||
            normalized == "avcodec" ||
            normalized == "inprocess" ||
            normalized == "in-process")
            return "libav";
        if (normalized == "pipe" ||
            normalized == "ffmpeg" ||
            normalized == "external")
            return "pipe";
        return "auto";
    }

    static bool isX264Encoder(const std::string &encoder)
    {
        std::string normalized;
        normalized.reserve(encoder.size());
        for (const char ch : encoder)
            normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        return normalized == "libx264" || normalized == "libx264rgb";
    }

    static std::string h264ThreadCountValue()
    {
        if (const char *value = std::getenv("APERTAR_H264_THREADS"); value && *value) {
            std::string normalized;
            for (const char ch : std::string(value))
                normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            if (normalized == "auto" || normalized == "0")
                return {};

            char *end = nullptr;
            const unsigned long parsed = std::strtoul(value, &end, 10);
            if (end && *end == '\0' && parsed > 0)
                return std::to_string(std::min<unsigned long>(parsed, 16ul));
        }

        const unsigned int cores = std::thread::hardware_concurrency();
        if (cores <= 2)
            return "1";
        return std::to_string(std::min(4u, cores - 1u));
    }

    static int h264PipeSizeBytes()
    {
        if (const char *value = std::getenv("APERTAR_H264_PIPE_BYTES"); value && *value) {
            char *end = nullptr;
            const unsigned long parsed = std::strtoul(value, &end, 10);
            if (end && *end == '\0' && parsed >= 65536ul)
                return static_cast<int>(std::min<unsigned long>(parsed, 16ul * 1024ul * 1024ul));
        }
        return 1024 * 1024;
    }

    static size_t h264QueueDepth()
    {
        if (const char *value = std::getenv("APERTAR_H264_QUEUE_FRAMES"); value && *value) {
            char *end = nullptr;
            const unsigned long parsed = std::strtoul(value, &end, 10);
            if (end && *end == '\0' && parsed >= 2)
                return static_cast<size_t>(std::min<unsigned long>(parsed, 16ul));
        }
        return 6;
    }

    static unsigned int h264CopyThreadCount()
    {
        // One memory-copy worker preserves capture order before timestamped encoding.
        return 1;
    }

    static void updateAtomicMax(std::atomic<uint64_t> &target, uint64_t value)
    {
        uint64_t current = target.load(std::memory_order_relaxed);
        while (value > current &&
               !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
        }
    }

    uint64_t frameBudgetMs() const
    {
        if (!(fps_ > 0.0))
            return 33;
        return static_cast<uint64_t>(std::max(1.0, std::ceil(1000.0 / fps_)));
    }

    uint64_t copySlowThresholdMs() const
    {
        return std::max<uint64_t>(8, frameBudgetMs() / 2);
    }

    static void tunePipeSize(int fd)
    {
#ifdef F_SETPIPE_SZ
        if (fd >= 0)
            (void)::fcntl(fd, F_SETPIPE_SZ, h264PipeSizeBytes());
#else
        (void)fd;
#endif
    }

#if APERTARCORE_HAS_LIBAV
    bool startLibavEncoder(const std::string &encoder,
                           const std::string &preset,
                           const std::string &tune,
                           const std::string &crf,
                           const std::string &qp,
                           const std::string &threads,
                           const std::string &bitrate,
                           const std::string &maxrate,
                           const std::string &bufsize,
                           const std::string &x264Params,
                           std::string *error)
    {
        closeLibavEncoder();

        const std::string outputPath = tempPath_.string();
        ApertarLibavH264Config config;
        config.outputPath = outputPath.c_str();
        config.encoder = encoder.c_str();
        config.preset = preset.c_str();
        config.tune = tune.c_str();
        config.crf = crf.c_str();
        config.qp = qp.c_str();
        config.threads = threads.c_str();
        config.bitrate = bitrate.c_str();
        config.maxrate = maxrate.c_str();
        config.bufsize = bufsize.c_str();
        config.x264Params = x264Params.c_str();
        config.width = width_;
        config.height = height_;
        config.fps = fps_;
        config.freeRunTimecode = freeRunTimecode_;
        config.tcOffsetUs = timecodeSlot_.offsetUs;
        config.tcPeriodNum = timecodeSlot_.periodNum;
        config.tcPeriodDen = timecodeSlot_.periodDen;
        return libavEncoder_.open(config, error);
    }

    bool encodeLibavFrame(const std::vector<uint8_t> &yuv, int64_t timestampUs)
    {
        if (!libavEncoder_.isOpen() || yuv.size() < frameBytes_)
            return false;

        std::string error;
        const bool success = libavEncoder_.encode(yuv.data(), yuv.size(), timestampUs, &error);
        if (!success) failure_.set(error);
        if (!success && !error.empty())
            std::cerr << "ApertarCore H.264 libav encode failed: " << error << "\n";
        return success;
    }

    bool flushLibavEncoder()
    {
        std::string error;
        const bool success = libavEncoder_.finish(&error);
        if (!success) failure_.set(error);
        if (!success && !error.empty())
            std::cerr << "ApertarCore H.264 libav finalize failed: " << error << "\n";
        return success;
    }

    void closeLibavEncoder()
    {
        libavEncoder_.closeSession();
    }
#endif

    static bool copyYuv420Frame(const uint8_t *base,
                                uint32_t width,
                                uint32_t height,
                                const uint32_t planeOffsets[3],
                                const uint32_t planePitches[3],
                                std::vector<uint8_t> *out)
    {
        if (!base || !planeOffsets || !planePitches || !out || width < 2 || height < 2)
            return false;

        const uint32_t chromaWidth = width / 2;
        const uint32_t chromaHeight = height / 2;
        const size_t yBytes = static_cast<size_t>(width) * height;
        const size_t uvBytes = static_cast<size_t>(chromaWidth) * chromaHeight;
        const size_t frameBytes = yBytes + (uvBytes * 2u);
        if (out->size() != frameBytes)
            out->resize(frameBytes);

        uint8_t *dstY = out->data();
        uint8_t *dstU = dstY + yBytes;
        uint8_t *dstV = dstU + uvBytes;
        const uint8_t *srcY = base + planeOffsets[0];
        const uint8_t *srcU = base + planeOffsets[1];
        const uint8_t *srcV = base + planeOffsets[2];
        const uint32_t yPitch = planePitches[0] ? planePitches[0] : width;
        const uint32_t uPitch = planePitches[1] ? planePitches[1] : chromaWidth;
        const uint32_t vPitch = planePitches[2] ? planePitches[2] : chromaWidth;

        if (yPitch == width &&
            uPitch == chromaWidth &&
            vPitch == chromaWidth &&
            planeOffsets[1] == planeOffsets[0] + yBytes &&
            planeOffsets[2] == planeOffsets[1] + uvBytes) {
            std::memcpy(dstY, srcY, frameBytes);
            return true;
        }

        for (uint32_t row = 0; row < height; ++row) {
            std::memcpy(dstY + static_cast<size_t>(row) * width,
                        srcY + static_cast<size_t>(row) * yPitch,
                        width);
        }
        for (uint32_t row = 0; row < chromaHeight; ++row) {
            std::memcpy(dstU + static_cast<size_t>(row) * chromaWidth,
                        srcU + static_cast<size_t>(row) * uPitch,
                        chromaWidth);
            std::memcpy(dstV + static_cast<size_t>(row) * chromaWidth,
                        srcV + static_cast<size_t>(row) * vPitch,
                        chromaWidth);
        }
        return true;
    }

    std::vector<uint8_t> acquireFrameBuffer(size_t size)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = framePool_.begin(); it != framePool_.end(); ++it) {
            if (it->size() == size) {
                std::vector<uint8_t> buffer = std::move(*it);
                framePool_.erase(it);
                return buffer;
            }
        }
        return std::vector<uint8_t>(size);
    }

    void recycleFrameBufferLocked(std::vector<uint8_t> buffer)
    {
        if (buffer.empty() || buffer.size() != frameBytes_)
            return;
        if (framePool_.size() >= maxQueuedFrames_)
            return;
        framePool_.push_back(std::move(buffer));
    }

    void recycleFrameBuffer(std::vector<uint8_t> buffer)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        recycleFrameBufferLocked(std::move(buffer));
    }

    static bool writeAll(int fd, const uint8_t *data, size_t size)
    {
        const uint8_t *cursor = data;
        size_t remaining = size;
        while (remaining > 0) {
            const ssize_t written = ::write(fd, cursor, remaining);
            if (written < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (written == 0)
                return false;
            cursor += written;
            remaining -= static_cast<size_t>(written);
        }
        return true;
    }

    void closeWriteFd()
    {
        if (writeFd_ >= 0) {
            ::close(writeFd_);
            writeFd_ = -1;
        }
    }

    void waitForFinalizer()
    {
        if (finalizer_.joinable())
            finalizer_.join();
    }

    static void releasePreviewJob(PreviewJob &job)
    {
        if (!job.release)
            return;
        std::function<void()> release = std::move(job.release);
        release();
    }

    void recycleEncodeJob(EncodeJob &job)
    {
        recycleFrameBuffer(std::move(job.yuv));
    }

    void stopInternal(bool waitForFinalize)
    {
        if (finalizer_.joinable()) {
            if (waitForFinalize)
                waitForFinalizer();
            return;
        }

        const bool hadSession = worker_.joinable() || childPid_ > 0 || writeFd_ >= 0;
        if (!hadSession)
            return;

        active_.store(false, std::memory_order_release);
        std::deque<PreviewJob> cancelledJobs;
        std::deque<EncodeJob> cancelledEncodeJobs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        for (PreviewJob &job : cancelledJobs)
            releasePreviewJob(job);
        cancelledEncodeJobs.clear();
        cv_.notify_all();
        encodeCv_.notify_all();

        finalizing_.store(true, std::memory_order_release);
        finalizer_ = std::thread(&H264PreviewRecorder::finalizeStop, this);
        if (waitForFinalize)
            waitForFinalizer();
    }

    void finalizeStop()
    {
        for (std::thread &copyWorker : copyWorkers_) {
            if (copyWorker.joinable())
                copyWorker.join();
        }
        copyWorkers_.clear();

        if (worker_.joinable())
            worker_.join();

        closeWriteFd();

        int status = 0;
        if (childPid_ > 0) {
            while (::waitpid(childPid_, &status, 0) < 0 && errno == EINTR) {
            }
        }

        std::error_code ec;
        if (mediumDead_.load(std::memory_order_acquire)) {
            std::cerr << "ApertarCore H.264: medium gone, leaving " << tempPath_ << " unfinalised\n";
        } else if (!tempPath_.empty() && std::filesystem::exists(tempPath_, ec)) {
            ec.clear();
            if (std::filesystem::file_size(tempPath_, ec) > 0) {
                ec.clear();
                std::filesystem::rename(tempPath_, finalPath_, ec);
                if (ec) {
                    std::filesystem::copy_file(tempPath_,
                                               finalPath_,
                                               std::filesystem::copy_options::overwrite_existing,
                                               ec);
                    if (ec) failure_.set("Could not finalize the H.264 clip: " + ec.message());
                    else {
                        std::error_code removeEc;
                        std::filesystem::remove(tempPath_, removeEc);
                    }
                }
            }
        }

        if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
            failure_.set("H.264 encoder exited with code " + std::to_string(WEXITSTATUS(status)));
            std::cerr << "ApertarCore H.264 encoder exited with code "
                      << WEXITSTATUS(status) << "\n";
        } else if (WIFSIGNALED(status)) {
            failure_.set("H.264 encoder was terminated by signal " + std::to_string(WTERMSIG(status)));
            std::cerr << "ApertarCore H.264 encoder stopped by signal "
                      << WTERMSIG(status) << "\n";
        }

        const uint64_t queued = framesQueued_.load(std::memory_order_relaxed);
        const uint64_t written = framesWritten_.load(std::memory_order_relaxed);
        const uint64_t dropped = droppedFrames_.load(std::memory_order_relaxed);
        const uint64_t skippedStopping = skippedStoppingFrames_.load(std::memory_order_relaxed);
        const uint64_t failures = writeFailures_.load(std::memory_order_relaxed);
        const uint64_t peakQueue = peakQueueDepth_.load(std::memory_order_relaxed);
        const uint64_t maxCopyMs = maxCopyMs_.load(std::memory_order_relaxed);
        const uint64_t slowCopies = slowCopies_.load(std::memory_order_relaxed);
        const uint64_t maxWriteMs = maxWriteMs_.load(std::memory_order_relaxed);
        const uint64_t slowWrites = slowWrites_.load(std::memory_order_relaxed);
        if (queued > 0 || written > 0 || dropped > 0 || skippedStopping > 0 || failures > 0) {
            std::cerr << "ApertarCore H.264 recording stats: "
                      << "queued=" << queued
                      << " written=" << written
                      << " dropped_queue_full=" << dropped
                      << " skipped_stopping=" << skippedStopping
                      << " write_failures=" << failures
                      << " peak_queue=" << peakQueue << "/" << maxQueuedFrames_
                      << " max_copy_ms=" << maxCopyMs
                      << " slow_copies=" << slowCopies
                      << " max_write_ms=" << maxWriteMs
                      << " slow_writes=" << slowWrites
                      << "\n";
        }

        std::deque<PreviewJob> cancelledJobs;
        std::deque<EncodeJob> cancelledEncodeJobs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cancelledJobs.swap(queue_);
            cancelledEncodeJobs.swap(encodeQueue_);
            framePool_.clear();
            stopping_ = false;
        }
        for (PreviewJob &job : cancelledJobs)
            releasePreviewJob(job);
        cancelledEncodeJobs.clear();
        childPid_ = -1;
        folderPath_.clear();
        finalPath_.clear();
        tempPath_.clear();
        clipName_.clear();
        width_ = 0;
        height_ = 0;
        frameBytes_ = 0;
        fps_ = 0.0;
        finalizing_.store(false, std::memory_order_release);
    }

    void copyLoop()
    {
        while (true) {
            PreviewJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() {
                    return stopping_ || !queue_.empty();
                });

                if (queue_.empty()) {
                    if (stopping_)
                        break;
                    continue;
                }

                job = std::move(queue_.front());
                queue_.pop_front();
            }

            EncodeJob encodeJob;
            encodeJob.timestampUs = job.timestampUs;
            const auto copyStart = std::chrono::steady_clock::now();
            encodeJob.yuv = acquireFrameBuffer(frameBytes_);
            const bool copied = copyYuv420Frame(job.base,
                                                job.width,
                                                job.height,
                                                job.planeOffsets.data(),
                                                job.planePitches.data(),
                                                &encodeJob.yuv);
            const uint64_t copyMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - copyStart).count());
            updateAtomicMax(maxCopyMs_, copyMs);
            if (copyMs > copySlowThresholdMs())
                slowCopies_.fetch_add(1, std::memory_order_relaxed);

            releasePreviewJob(job);
            if (!copied) {
                writeFailures_.fetch_add(1, std::memory_order_relaxed);
                failure_.set("Could not copy the H.264 recording frame.");
                active_.store(false, std::memory_order_release);
                break;
            }

            bool queuedForEncode = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (encodeQueue_.size() < maxQueuedFrames_) {
                    encodeQueue_.push_back(std::move(encodeJob));
                    updateAtomicMax(peakQueueDepth_, static_cast<uint64_t>(queue_.size() + encodeQueue_.size()));
                    queuedForEncode = true;
                }
            }
            if (queuedForEncode) {
                encodeCv_.notify_one();
            } else {
                const uint64_t dropped = droppedFrames_.fetch_add(1, std::memory_order_relaxed) + 1;
                if (dropWarning_) dropWarning_->markDropped();
                if (dropped == 1 || (dropped % 30) == 0) {
                    std::cerr << "ApertarCore H.264 drop[queue-full]: total="
                              << dropped << "\n";
                }
                recycleEncodeJob(encodeJob);
            }
        }
        { std::lock_guard lock(mutex_); copyingDone_ = true; }
        encodeCv_.notify_all();
    }

    void encoderLoop()
    {
        while (true) {
            EncodeJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                encodeCv_.wait(lock, [this]() {
                    return copyingDone_ || !encodeQueue_.empty();
                });

                if (encodeQueue_.empty()) {
                    if (copyingDone_)
                        break;
                    continue;
                }

                job = std::move(encodeQueue_.front());
                encodeQueue_.pop_front();
            }

            const auto writeStart = std::chrono::steady_clock::now();
            bool wroteFrame = false;
#if APERTARCORE_HAS_LIBAV
            if (backend_ == EncoderBackend::Libav)
                wroteFrame = encodeLibavFrame(job.yuv, job.timestampUs);
            else
#endif
                wroteFrame = writeFd_ >= 0 && writeAll(writeFd_, job.yuv.data(), job.yuv.size());
            const uint64_t writeMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - writeStart).count());
            updateAtomicMax(maxWriteMs_, writeMs);
            if (writeMs > frameBudgetMs())
                slowWrites_.fetch_add(1, std::memory_order_relaxed);

            if (!wroteFrame) {
                writeFailures_.fetch_add(1, std::memory_order_relaxed);
                failure_.set("H.264 encoding or media writing failed.");
                active_.store(false, std::memory_order_release);
                std::deque<PreviewJob> cancelledJobs;
                std::deque<EncodeJob> cancelledEncodeJobs;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    stopping_ = true;
                    cancelledJobs.swap(queue_);
                    cancelledEncodeJobs.swap(encodeQueue_);
                }
                for (PreviewJob &cancelledJob : cancelledJobs)
                    releasePreviewJob(cancelledJob);
                cancelledEncodeJobs.clear();
                cv_.notify_all();
                encodeCv_.notify_all();
                recycleEncodeJob(job);
                break;
            }
            framesWritten_.fetch_add(1, std::memory_order_relaxed);
            if (frameWritten_) frameWritten_(job.timestampUs);
            recycleEncodeJob(job);
        }

#if APERTARCORE_HAS_LIBAV
        if (backend_ == EncoderBackend::Libav) {
            if (!flushLibavEncoder())
                writeFailures_.fetch_add(1, std::memory_order_relaxed);
            closeLibavEncoder();
            return;
        }
#endif
        closeWriteFd();
    }

    RecordingFailure failure_;
    std::function<void(int64_t)> frameWritten_;
    bool freeRunTimecode_ = false;
    TimecodeSlot timecodeSlot_;   // the take's slot timecode (design 6.3); set before startAtFolder
    bool copyingDone_ = false;
    std::atomic<bool> finalizing_{false};
    std::atomic<bool> active_{false};
    std::atomic<uint64_t> framesQueued_{0};
    std::atomic<uint64_t> framesWritten_{0};
    std::atomic<uint64_t> droppedFrames_{0};
    RecordingDropWarning *dropWarning_ = nullptr;
    std::atomic<uint64_t> skippedStoppingFrames_{0};
    std::atomic<uint64_t> writeFailures_{0};
    std::atomic<uint64_t> peakQueueDepth_{0};
    std::atomic<uint64_t> maxCopyMs_{0};
    std::atomic<uint64_t> slowCopies_{0};
    std::atomic<uint64_t> maxWriteMs_{0};
    std::atomic<uint64_t> slowWrites_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable encodeCv_;
    std::deque<PreviewJob> queue_;
    std::deque<EncodeJob> encodeQueue_;
    std::vector<std::vector<uint8_t>> framePool_;
    std::vector<std::thread> copyWorkers_;
    std::thread worker_;
    std::thread finalizer_;
    std::atomic<bool> mediumDead_{false};
    std::filesystem::path folderPath_;
    std::filesystem::path finalPath_;
    std::filesystem::path tempPath_;
    std::string clipName_;
    uint32_t width_ = 0;
    uint32_t height_ = 0;
    size_t frameBytes_ = 0;
    double fps_ = 0.0;
    pid_t childPid_ = -1;
    int writeFd_ = -1;
    bool stopping_ = false;
    size_t maxQueuedFrames_ = 6;
    unsigned int copyThreadCount_ = 2;
    EncoderBackend backend_ = EncoderBackend::Pipe;
#if APERTARCORE_HAS_LIBAV
    LibavH264EncoderClient libavEncoder_;
#endif
};

class PhotoCaptureWriter {
public:
    void setErrorCallback(std::function<void(const std::string &)> callback) { errorCallback_ = std::move(callback); }
    void setDrainedCallback(std::function<void()> callback) { drainedCallback_ = std::move(callback); }
    std::string error() const { return failure_.message(); }
    bool busy() const { return pending_.load(std::memory_order_acquire) != 0; }
    ~PhotoCaptureWriter()
    {
        stop();
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stopping_ = true;
        }
        cv_.notify_all();

        if (worker_.joinable())
            worker_.join();

        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        stopping_ = false;
    }

    bool enqueue(std::vector<uint8_t> rawBytes,
                 RawFrameView frame,
                 CdngEncoder::Metadata metadata,
                 std::string basePath,
                 PhotoCaptureFormat format,
                 StillRenderSettings rendering,
                 std::function<void()> onSaved)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) return false;
        if (!worker_.joinable()) {
            stopping_ = false;
            worker_ = std::thread(&PhotoCaptureWriter::workerLoop, this);
        }

        if (queue_.size() >= maxQueuedFrames_) {
            ++droppedFrames_;
            if (droppedFrames_ == 1 || (droppedFrames_ % 10) == 0) {
                std::cerr << "ApertarCore photo drop[queue-full]: total="
                          << droppedFrames_ << "\n";
            }
            return false;
        }

        if (pending_.load(std::memory_order_acquire) == 0) failure_.reset();
        queue_.push_back(FrameJob{
            std::move(rawBytes),
            frame,
            std::move(metadata),
            std::move(basePath),
            format,
            std::move(rendering),
            std::move(onSaved),
        });
        ++pending_;
        cv_.notify_one();
        return true;
    }

private:
    struct FrameJob {
        std::vector<uint8_t> rawBytes;
        RawFrameView frame;
        CdngEncoder::Metadata metadata;
        std::string basePath;
        PhotoCaptureFormat format = PhotoCaptureFormat::Dng;
        StillRenderSettings rendering;
        std::function<void()> onSaved;
    };

    bool writeDngStill(CdngEncoder &encoder, FrameJob &job, const std::filesystem::path &finalPath)
    {
        job.frame.data = job.rawBytes.data();
        std::vector<uint8_t> dng16Bytes;
        RawFrameView dngFrame;
        CdngEncoder::Metadata dngMetadata;
        std::string dngError;
        if (!prepare16BitDngStillFrame(job.frame,
                                       job.metadata,
                                       &dng16Bytes,
                                       &dngFrame,
                                       &dngMetadata,
                                       &dngError)) {
            throw std::runtime_error(dngError.empty()
                                         ? "could not prepare 16-bit DNG still"
                                         : dngError);
        }

        AtomicStillFile output(finalPath);
        encoder.writeDngFile(output.path(), dngFrame, dngMetadata, output.fd());
        const uint64_t minimumSize = dngMetadata.compression == CdngCompression::Uncompressed
            ? uint64_t(dngFrame.width) * dngFrame.height * 2 + 8 : 16;
        output.commit(minimumSize);
        return true;
    }

    bool writeProcessedStill(FrameJob &job,
                             const std::filesystem::path &finalPath,
                             PhotoCaptureFormat format,
                             std::string *error)
    {
        job.frame.data = job.rawBytes.data();
        ProcessedRgbStill image;
        if (!processRawFrameToRgbStill(job.frame, job.metadata, job.rendering, &image, error))
            return false;

        std::vector<uint8_t> encoded;
        bool encodedOk = false;
        if (format == PhotoCaptureFormat::Jpeg || format == PhotoCaptureFormat::DngJpeg)
            encodedOk = encodeProcessedJpeg(image, &encoded);
        else if (format == PhotoCaptureFormat::Png || format == PhotoCaptureFormat::DngPng)
            encodedOk = encodeProcessedPng(image, &encoded);
        else if (format == PhotoCaptureFormat::Tiff || format == PhotoCaptureFormat::DngTiff)
            encodedOk = encodeProcessedTiff(image, &encoded);

        if (!encodedOk) {
            setStillError(error, "Could not encode processed still image.");
            return false;
        }
        return writeBytesAtomically(finalPath, encoded, error);
    }

    void workerLoop()
    {
        CdngEncoder encoder;

        while (true) {
            FrameJob job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                cv_.wait(lock, [this]() {
                    return stopping_ || !queue_.empty();
                });

                if (queue_.empty()) {
                    if (stopping_)
                        return;
                    continue;
                }

                job = std::move(queue_.front());
                queue_.pop_front();
            }

            bool saved = false;
            try {
                const std::filesystem::path basePath(job.basePath);
                if (photoFormatWritesDng(job.format))
                    writeDngStill(encoder, job, withPhotoExtension(basePath, ".dng"));

                if (photoFormatWritesPreview(job.format)) {
                    if (job.rawBytes.empty()) {
                        throw std::runtime_error("processed still requested without a raw frame");
                    }

                    const char *extension = ".jpg";
                    if (job.format == PhotoCaptureFormat::Png ||
                        job.format == PhotoCaptureFormat::DngPng) {
                        extension = ".png";
                    } else if (job.format == PhotoCaptureFormat::Tiff ||
                               job.format == PhotoCaptureFormat::DngTiff) {
                        extension = ".tif";
                    }

                    std::string encodeError;
                    if (!writeProcessedStill(job,
                                             withPhotoExtension(basePath, extension),
                                             job.format,
                                             &encodeError)) {
                        throw std::runtime_error(encodeError.empty()
                                                     ? "processed still write failed"
                                                     : encodeError);
                    }
                }
                saved = true;
            } catch (const std::exception &e) {
                std::cerr << "ApertarCore photo write failed for "
                          << job.basePath << ": " << e.what() << "\n";
                const bool firstFailure = failure_.message().empty();
                failure_.set(e.what());
                if (firstFailure && errorCallback_) errorCallback_(e.what());
            }
            if (saved && job.onSaved) job.onSaved();
            if (pending_.fetch_sub(1, std::memory_order_acq_rel) == 1 && drainedCallback_)
                drainedCallback_();
        }
    }

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<FrameJob> queue_;
    std::thread worker_;
    uint64_t droppedFrames_ = 0;
    bool stopping_ = false;
    std::atomic<unsigned> pending_{0};
    const size_t maxQueuedFrames_ = 12;
    RecordingFailure failure_;
    std::function<void(const std::string &)> errorCallback_;
    std::function<void()> drainedCallback_;
};

#endif

#if APERTARCORE_HAS_LIBCAMERA

// The I2C node the Core's subdev lookups are limited to, "" = every subdev (today's behaviour). A secondary is
// always limited to its node (one that matched no node gets a scope nothing lies under). The primary is limited to
// cam0's node when a sensor subdev is there; with none (a one-sensor rig on cam1, or cam0's sensor missing) it
// looks everywhere as before.
std::string subdevScopeNode()
{
    auto &state = cameraSelection();
    std::lock_guard<std::mutex> lock(state.mutex);
    resolveCameraSelectionLocked(state);
    if (cameraIsSecondary(state.value))
        return state.node.valid ? state.node.path : std::string("/-");
    if (!state.node.valid)
        return {};
    return cameraport::sensorSubdevUnder({}, state.node.path) ? state.node.path : std::string();
}

// Returns an open descriptor for the imx585 subdev under the Core's I2C node, or -1.
int openImx585Subdev()
{
    const std::string node = cameraport::findSubdevNode({}, subdevScopeNode(), "imx585");
    if (node.empty())
        return -1;
    return ::open(("/dev/" + node).c_str(), O_RDWR | O_CLOEXEC);
}

bool imx585SubdevPresent()
{
    const int fd = openImx585Subdev();
    if (fd < 0)
        return false;
    ::close(fd);
    return true;
}

// True when a sensor subdev of another known family (IMX283, IMX294, IMX477, IMX577) is on the Core's I2C node: the
// sensor is positively not an IMX585. A missing imx585 subdev alone proves nothing (the driver may still be binding
// at boot).
bool otherSensorSubdevPresent()
{
    for (const auto &subdev : cameraport::subdevsUnder({}, subdevScopeNode())) {
        const SensorFamily family = detectSensorFamily(subdev.name);
        if (family != SensorFamily::Unknown && family != SensorFamily::Imx585)
            return true;
    }
    return false;
}

// The camera this Core opens, from the libcamera list: a secondary takes the camera on its own port or nothing
// (never front()); the primary prefers cam0's port, else the first non-USB camera, else front() as before.
std::shared_ptr<libcamera::Camera> pickCamera(const std::vector<std::shared_ptr<libcamera::Camera>> &cameras)
{
    std::string value;
    cameraport::Node node;
    {
        auto &state = cameraSelection();
        std::lock_guard<std::mutex> lock(state.mutex);
        resolveCameraSelectionLocked(state);
        value = state.value;
        node = state.node;
    }
    const auto notUsb = [](const auto &camera) {
        return camera && camera->id().find("/usb") == std::string::npos;
    };
    if (cameraIsSecondary(value) || node.valid) {
        const auto own = std::find_if(cameras.begin(), cameras.end(), [&](const auto &camera) {
            return notUsb(camera) && cameraport::cameraIdUnder(camera->id(), node.path);
        });
        if (own != cameras.end())
            return *own;
        if (cameraIsSecondary(value))
            return nullptr;
    }
    const auto selected = std::find_if(cameras.begin(), cameras.end(), notUsb);
    return selected != cameras.end() ? *selected : cameras.empty() ? nullptr : cameras.front();
}

// What the session opened: its id and port for the state, and the primary's fallback guard. When config.txt names a
// sensor on cam0 and the camera opened lies on another port (cam0's sensor failed to probe), the primary records as
// today but saves no camera settings, so cam0's saved choice (Clear HDR, 16 bit, 4K) survives until the IMX585 is back.
void recordOpenedCamera(const std::string &cameraId)
{
    auto &state = cameraSelection();
    bool fallback = false;
    std::string port;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        resolveCameraSelectionLocked(state);
        state.openedId = cameraId;
        state.openedPort = cameraport::portOfCameraId({}, cameraId);
        port = state.openedPort;
        fallback = !cameraIsSecondary(state.value) && state.node.valid &&
                   !cameraport::cameraIdUnder(cameraId, state.node.path) && cameraport::configNamesPort({}, "cam0");
        state.noPersist = fallback;
    }
    if (fallback)
        std::cerr << "ApertarCore camera: config.txt names a sensor on cam0 but " << cameraId
                  << " is open (port " << (port.empty() ? "?" : port)
                  << "); camera settings are not saved in this fallback.\n";
}

// The primary's wait for cam0's sensor subdev when config.txt names a sensor on cam0: a boot may not have probed it
// yet, and the primary would otherwise hand cam1's sensor to itself. Once per process; 0.5 s polls up to 20 s.
void waitForCam0Subdev()
{
    cameraport::Node node;
    {
        auto &state = cameraSelection();
        std::lock_guard<std::mutex> lock(state.mutex);
        resolveCameraSelectionLocked(state);
        if (state.cam0Waited || cameraIsSecondary(state.value) || !state.node.valid)
            return;
        state.cam0Waited = true;
        node = state.node;
    }
    if (!cameraport::configNamesPort({}, "cam0") || cameraport::sensorSubdevUnder({}, node.path))
        return;
    if (!cameraport::waitForSensorSubdev({}, node.path, 20000, 500))
        std::cerr << "ApertarCore camera: config.txt names a sensor on cam0 but no subdev appeared under " << node.path
                  << " in 20 s; going on with the first camera libcamera lists.\n";
}

// Writes wide_dynamic_range and reads it back. Must run before libcamera's
// CameraManager starts: libcamera reads the sensor mode list at that point.
bool setSensorWideDynamicRange(bool enabled, std::string *error)
{
    const int fd = openImx585Subdev();
    if (fd < 0) {
        if (enabled && error)
            *error = "No imx585 subdev found for Clear HDR.";
        return !enabled;    // no WDR-capable sensor: fine when Clear HDR is off
    }

    v4l2_control ctrl{};
    ctrl.id = V4L2_CID_WIDE_DYNAMIC_RANGE;
    ctrl.value = enabled ? 1 : 0;
    bool ok = false;
    for (int attempt = 0; attempt < 4 && !ok; ++attempt) {
        // EBUSY while the previous stream is still winding down.
        if (::ioctl(fd, VIDIOC_S_CTRL, &ctrl) == 0) {
            v4l2_control check{};
            check.id = V4L2_CID_WIDE_DYNAMIC_RANGE;
            ok = ::ioctl(fd, VIDIOC_G_CTRL, &check) == 0 && check.value == ctrl.value;
        }
        if (!ok)
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    ::close(fd);
    if (!ok && error)
        *error = "imx585 did not accept wide_dynamic_range=" + std::to_string(ctrl.value);
    return ok;
}

constexpr uint32_t kImx585CidBase         = V4L2_CID_USER_BASE + 0x2000;   // imx585.c:31
constexpr uint32_t kImx585CidHdrThreshold = kImx585CidBase + 0;            // u16[2] {high, low}
constexpr uint32_t kImx585CidHdrBlend     = kImx585CidBase + 1;            // menu 0..7
constexpr uint32_t kImx585CidHdrGainAdder = kImx585CidBase + 5;            // menu 0..5

// Writes one imx585 ext control: a scalar, or a u16[2] pair when `pair` is set.
bool writeImx585ExtControl(uint32_t id, int32_t value, const uint16_t *pair, std::string *error)
{
    const int fd = openImx585Subdev();
    if (fd < 0) {
        if (error)
            *error = "No imx585 subdev found for HDR controls.";
        return false;
    }
    uint16_t buf[2] = {0, 0};
    v4l2_ext_control control{};
    control.id = id;
    if (pair) {
        buf[0] = pair[0];
        buf[1] = pair[1];
        control.size = sizeof(buf);
        control.p_u16 = buf;
    } else {
        control.value = value;
    }
    v4l2_ext_controls controls{};
    controls.which = V4L2_CTRL_WHICH_CUR_VAL;
    controls.count = 1;
    controls.controls = &control;
    const bool ok = ::ioctl(fd, VIDIOC_S_EXT_CTRLS, &controls) == 0;
    const int savedErrno = errno;
    ::close(fd);
    if (!ok && error)
        *error = "imx585 rejected HDR control 0x" + [&] {
            std::ostringstream hex;
            hex << std::hex << id;
            return hex.str();
        }() + ": " + std::strerror(savedErrno);
    return ok;
}

// Pushes the persisted merge knobs to the sensor. The driver caches them and re-applies at every stream start.
bool applyImx585HdrControls(const CaptureSettings &settings, std::string *error)
{
    const uint16_t pair[2] = {static_cast<uint16_t>(settings.hdrThresholdHigh),
                              static_cast<uint16_t>(settings.hdrThresholdLow)};
    return writeImx585ExtControl(kImx585CidHdrThreshold, 0, pair, error) &&
           writeImx585ExtControl(kImx585CidHdrBlend, static_cast<int32_t>(settings.hdrBlend), nullptr, error) &&
           writeImx585ExtControl(kImx585CidHdrGainAdder, static_cast<int32_t>(settings.hdrGainAdder), nullptr,
                                 error);
}

// Binning from the window the driver reports for the configured mode (ScalerCropMaximum,
// native pixels) over the output width. A driver whose crop is just the output size, or
// none, says nothing about binning: then a whole ratio of active width to output width
// of 2 or more counts as binning, and the source says it was inferred.
CameraController::SensorBinning binningFromProperties(const libcamera::ControlList &properties,
                                                      uint32_t outputWidth)
{
    CameraController::SensorBinning binning;
    if (outputWidth == 0)
        return binning;
    uint32_t activeWidth = 0;
    if (const auto areas = properties.get(libcamera::properties::PixelArrayActiveAreas); areas && !areas->empty())
        activeWidth = (*areas)[0].width;
    else if (const auto size = properties.get(libcamera::properties::PixelArraySize))
        activeWidth = size->width;
    const auto crop = properties.get(libcamera::properties::ScalerCropMaximum);
    if (crop)
        binning.crop = crop->toString();
    if (crop && (crop->width != outputWidth || outputWidth == activeWidth)) {
        binning.factor = std::max<uint32_t>(1, (crop->width + outputWidth / 2) / outputWidth);
        binning.source = "driver";
    } else if (activeWidth > 0) {
        binning.factor = activeWidth >= 2 * outputWidth && activeWidth % outputWidth == 0
            ? activeWidth / outputWidth : 1;
        binning.source = "inferred";
    }
    return binning;
}

// Every sensor mode with the frame rate libcamera allows for it, in both
// wide_dynamic_range states: configure() each mode and read FrameDurationLimits,
// as rpicam-apps' --list-cameras does. It needs the camera to itself and the only
// CameraManager in the process, so it runs before the first session's.
std::vector<CameraController::SensorMode> probeSensorModes()
{
    std::vector<CameraController::SensorMode> modes;
    const auto startedAt = std::chrono::steady_clock::now();
    const int subdevFd = openImx585Subdev();
    const bool hasClearHdr = subdevFd >= 0;
    if (subdevFd >= 0)
        ::close(subdevFd);

    for (const bool clearHdr : {false, true}) {
        if (clearHdr && !hasClearHdr)
            break;
        std::string error;
        if (!setSensorWideDynamicRange(clearHdr, &error)) {
            std::cerr << "ApertarCore sensor probe: " << error << "\n";
            break;
        }
        libcamera::CameraManager manager;
        if (manager.start() != 0) {
            std::cerr << "ApertarCore sensor probe: CameraManager failed to start\n";
            break;
        }
        {
            const auto cameras = manager.cameras();
            const std::shared_ptr<libcamera::Camera> camera = pickCamera(cameras);
            if (camera && camera->acquire() == 0) {
                auto config = camera->generateConfiguration({libcamera::StreamRole::Raw});
                if (config && config->size() > 0) {
                    const libcamera::StreamFormats formats = config->at(0).formats();
                    // An IMX585 is probed by its mode tables (one configure per offered row of the class);
                    // any other sensor by the sizes it advertises.
                    const bool tableProbe = detectSensorFamily(camera->id()) == SensorFamily::Imx585;
                    for (const auto &pixelFormat : formats.pixelformats()) {
                        RawBitDepth depth;
                        PixelPacking packing;
                        BayerPattern pattern;
                        if (!formatToRawView(pixelFormat, &depth, &packing, &pattern))
                            continue;
                        std::vector<libcamera::Size> probeSizes;
                        std::vector<uint32_t> probeBinning;     // the table's binning, per size (tableProbe only)
                        if (tableProbe) {
                            const uint32_t bits = static_cast<uint32_t>(rawBitDepthValue(depth));
                            if (clearHdr ? (bits != 12 && bits != 16) : (bits != 10 && bits != 12))
                                continue;       // 16-bit is Clear HDR only; Clear HDR has no 10-bit mode
                            const auto cls = apertar::imx585::classFor(bits, clearHdr);
                            for (const auto &row : apertar::imx585::offered(cls)) {
                                const auto transport = apertar::imx585::transportFor(cls, row);
                                probeSizes.emplace_back(transport.width, transport.height);
                                probeBinning.push_back(row.binned ? 2u : 1u);
                            }
                            for (const auto &advertised : formats.sizes(pixelFormat)) {
                                bool covered = false;
                                for (const auto &row : apertar::imx585::all(cls))
                                    covered = covered || apertar::imx585::transportFor(cls, row) ==
                                        apertar::imx585::Size{ advertised.width, advertised.height };
                                if (!covered)
                                    std::cerr << "ApertarCore sensor probe: " << pixelFormat.toString() << " "
                                              << advertised.toString() << (clearHdr ? " clear_hdr" : " sdr")
                                              << " is a driver mode with no IMX585 table row\n";
                            }
                        } else {
                            probeSizes = formats.sizes(pixelFormat);
                        }
                        for (size_t sizeIndex = 0; sizeIndex < probeSizes.size(); ++sizeIndex) {
                            const libcamera::Size size = probeSizes[sizeIndex];
                            config->at(0).pixelFormat = pixelFormat;
                            config->at(0).size = size;
                            config->sensorConfig = libcamera::SensorConfiguration();
                            config->sensorConfig->outputSize = size;
                            config->sensorConfig->bitDepth = rawBitDepthValue(depth);
                            if (config->validate() == libcamera::CameraConfiguration::Invalid ||
                                config->at(0).size != size || camera->configure(config.get()) != 0)
                                continue;

                            CameraController::SensorMode mode;
                            mode.format = pixelFormat.toString();
                            mode.bitDepth = static_cast<uint32_t>(rawBitDepthValue(depth));
                            mode.size = Resolution{size.width, size.height};
                            mode.clearHdr = clearHdr;
                            const auto &controls = camera->controls();
                            if (const auto limits = controls.find(&libcamera::controls::FrameDurationLimits);
                                limits != controls.end() && limits->second.min().get<int64_t>() > 0)
                                mode.maxFps = std::round(1e8 / double(limits->second.min().get<int64_t>())) / 100.0;
                            auto binning = binningFromProperties(camera->properties(), size.width);
                            if (tableProbe) {
                                binning.factor = probeBinning[sizeIndex];
                                binning.source = "table";
                            }
                            mode.crop = binning.crop;
                            mode.binning = binning.factor;
                            mode.binningSource = binning.source;
                            modes.push_back(std::move(mode));
                        }
                    }
                }
                camera->release();
            } else {
                std::cerr << "ApertarCore sensor probe: no camera to acquire\n";
            }
        }
        manager.stop();
    }

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startedAt).count();
    for (const auto &mode : modes)
        std::cerr << "ApertarCore sensor mode: " << mode.format << " " << mode.size.toString()
                  << (mode.clearHdr ? " clear_hdr" : " sdr") << " max_fps=" << mode.maxFps
                  << " crop=" << (mode.crop.empty() ? "-" : mode.crop)
                  << " binning=" << mode.binning << "(" << mode.binningSource << ")\n";
    std::cerr << "ApertarCore sensor probe: " << modes.size() << " modes in " << elapsedMs << " ms\n";
    return modes;
}

void probeSensorModesOnce()
{
    {
        std::lock_guard<std::mutex> lock(probedSensorModesMutex);
        if (sensorModesProbed)
            return;
        if (!boolEnvValue("APERTAR_SENSOR_PROBE", true)) {
            sensorModesProbed = true;
            return;
        }
    }
    auto modes = probeSensorModes();
    std::lock_guard<std::mutex> lock(probedSensorModesMutex);
    // Done only after a probe that found modes: a WDR EBUSY, a failed manager start or the wrong camera leaves the
    // pool empty, and the next start probes again.
    if (modes.empty())
        return;
    probedSensorModes = std::move(modes);
    sensorModesProbed = true;
}

#endif

} // namespace

class CameraController::CameraSession {
public:
    explicit CameraSession(PreviewCallback previewCallback,
                           AudioLevelCallback audioLevelCallback,
                           RecordingDropWarning &dropWarning, EventCallback exposureEvent)
        :
#if APERTARCORE_HAS_LIBCAMERA
          recorder_(&dropWarning), h264Recorder_(&dropWarning), proresRecorder_(&dropWarning),
#endif
          previewCallback_(std::move(previewCallback))
        , audioLevelCallback_(std::move(audioLevelCallback))
        , dropWarning_(dropWarning)
        , exposureEvent_(std::move(exposureEvent))
    {
#if APERTARCORE_HAS_LIBCAMERA
        photoWriter_.setDrainedCallback([this] { emitMediaWriteState(); });
        photoWriter_.setErrorCallback([this](const std::string &error) {
            if (exposureEvent_)
                exposureEvent_("{\"event\":\"photo_write_error\",\"photo_write_error\":\"" +
                    apertar::escapeJson(error) + "\"}");
        });
#endif
    }

    bool start(const CaptureSettings &requestedSettings, std::string *error)
    {
#if APERTARCORE_HAS_LIBCAMERA
        CaptureSettings settings = requestedSettings;
        // Clear HDR is an IMX585 feature. The sensor family is only known once libcamera has picked the camera,
        // below, but the IMX585 subdev is touched before that: with another sensor positively on the bus (an IMX283,
        // IMX294, IMX477 or IMX577 carrying a Clear HDR setting over from an IMX585) Clear HDR is cleared here, as the
        // sanitiser does for the family later. A subdev that is merely not found yet (the driver still binding at
        // boot, or an open() failure) keeps the setting: setSensorWideDynamicRange fails the start with its error
        // and the saved choice is not rewritten.
        waitForCam0Subdev();
        const bool otherSensor = (sensorFamily_ != SensorFamily::Unknown && sensorFamily_ != SensorFamily::Imx585) ||
                                 otherSensorSubdevPresent();
        if (settings.clearHdr && otherSensor && !imx585SubdevPresent()) {
            std::cerr << "ApertarCore Clear HDR cleared: no imx585 sensor on the bus.\n";
            settings.clearHdr = false;
        }
        settings_ = settings;
        {
            std::lock_guard<std::mutex> lock(whiteBalanceMutex_);
            whiteBalanceMeasured_ = {};
            measuredExposureUs_ = 0;
            measuredAnalogueGain_ = 0;
            measuredCcm_.reset();
        }

        const bool automaticTuning = settings.tuningFile.empty();
        const auto tuningPipeline = tuning::nativePipeline();
        const auto tuningDirectories = tuning::defaultDirectories(tuningPipeline);
        // Automatic tuning only: a tuning file the user picked is used as given.
        const auto automaticTuningPath = [&](std::string path) {
            return settings.clearHdr ? tuning::clearHdrVariant(path, tuningPipeline) : path;
        };
        // Preview temporal denoise switched off: libcamera loads a copy of the resolved tuning file without
        // its rpi.denoise tdn blocks. tuningPath stays the resolved file; activePath is what libcamera loads.
        // H.264 and ProRes record the ISP output, so they always get the tuning file as it is.
        const bool ispOutputRecorded = !settings.photoModeEnabled && isProcessedVideoFormat(settings.recordingFormat);
        std::string activePath;
        const auto loadablePath = [&](const std::string &path) {
            activePath = path;
            if (!settings.previewTdn && !ispOutputRecorded) {
                std::string note;
                activePath = tuning::previewTuningPath(path, tuningPipeline, note);
                if (!note.empty())
                    std::cerr << "ApertarCore preview tdn: " << note << "\n";
            }
            // A calibrated lens on the Pinefeat adapter: the tuning file gets its rpi.af (libcamera autofocus).
            if (const auto af = tuning::currentLensAf()) {
                std::string note;
                const std::string withAf = tuning::withLensAf(activePath, *af, tuningPipeline, note);
                std::cerr << "ApertarCore lens AF: " << (note.empty() ? "rpi.af from the lens calibration, " + withAf : note) << "\n";
                activePath = withAf;
            }
            setActiveTuningFile(activePath);
            return activePath;
        };
        std::string tuningPath = automaticTuning
            ? automaticTuningPath(tuning::preselectDefault(tuningDirectories, tuningPipeline,
                                                                       "/sys/class/video4linux", subdevScopeNode()))
            : settings.tuningFile;
        if (automaticTuning && settings.clearHdr && tuningPath.find("_clearHDR") == std::string::npos)
            std::cerr << "ApertarCore Clear HDR tuning variant (<sensor>_clearHDR.json) not found; "
                         "the default tuning may give a black frame.\n";
        applyProcessTuningFile(loadablePath(tuningPath));
        const auto ispProfile = activeIspColorProfile(settings);
        const bool logPreview = ispProfile != ProresColorProfile::Standard;
        bool derivedTuningApplied = false;
        std::shared_ptr<PreviewExposureReference> exposureReference;

        probeSensorModesOnce();
        if (!setSensorWideDynamicRange(settings.clearHdr, error))
            return false;
        if (settings.clearHdr && !applyImx585HdrControls(settings, error))
            return false;

        // Usually one pass: sysfs identifies the sensor before the IPA starts.
        // Multiple sensors need one restart after the actual camera is selected.
        for (unsigned attempt = 0; attempt < 3; ++attempt) {
            cameraManager_ = std::make_unique<libcamera::CameraManager>();
            if (const int ret = cameraManager_->start(); ret != 0) {
                setError(error, "libcamera CameraManager failed to start, code " + std::to_string(ret));
                cameraManager_.reset();
                return false;
            }

            std::vector<std::shared_ptr<libcamera::Camera>> cameras = cameraManager_->cameras();
            if (cameras.empty()) {
                setError(error, "No libcamera cameras are available.");
                cameraManager_->stop();
                cameraManager_.reset();
                return false;
            }

            camera_ = pickCamera(cameras);

            if (!camera_) {
                setError(error, "Failed to select a libcamera camera.");
                stop();
                return false;
            }

            monochromeSensor_ = false;
            bool haveCfaProperty = false;
#if defined(LIBCAMERA_HAS_DRAFT_VENDOR_PROPERTIES_COLOR_FILTER_ARRANGEMENT)
            if (auto cfa = camera_->properties().get(libcamera::properties::draft::ColorFilterArrangement)) {
                haveCfaProperty = true;
                monochromeSensor_ = *cfa == libcamera::properties::draft::MONO;
            }
#endif
            if (!haveCfaProperty) {
                const auto raw = camera_->generateConfiguration({libcamera::StreamRole::Raw});
                RawBitDepth depth;
                PixelPacking packing;
                BayerPattern pattern;
                if (raw && raw->size() > 0 && formatToRawView(raw->at(0).pixelFormat, &depth, &packing, &pattern))
                    monochromeSensor_ = pattern == BayerPattern::Monochrome;
            }
            if (automaticTuning) {
                const auto model = camera_->properties().get(libcamera::properties::Model);
                const std::string defaultPath = model
                    ? automaticTuningPath(tuning::defaultForSensor(std::string(*model), tuningDirectories,
                                                                    tuningPipeline, monochromeSensor_))
                    : std::string{};
                if (defaultPath != tuningPath) {
                    if (attempt != 0 || derivedTuningApplied) {
                        setError(error, "Camera selection changed while resolving default tuning.");
                        cameras.clear();
                        stop();
                        return false;
                    }
                    cameras.clear();
                    camera_.reset();
                    cameraManager_->stop();
                    cameraManager_.reset();
                    tuningPath = defaultPath;
                    applyProcessTuningFile(loadablePath(tuningPath));
                    continue;
                }
                if (tuningPath.empty())
                    std::cerr << "ApertarCore no readable default tuning for "
                              << model.value_or("unknown sensor") << " on " << tuning::pipelineName(tuningPipeline)
                              << "; using libcamera fallback.\n";
            }
            if (logPreview && !derivedTuningApplied) {
                std::string derivedPath, why;
                exposureReference=std::make_shared<PreviewExposureReference>();
                if (!makeProresIspTuning(activePath, ispProfile, monochromeSensor_, derivedPath, why, exposureReference.get())) {
                    setError(error, why);
                    cameras.clear();
                    stop();
                    return false;
                }
                cameras.clear();
                camera_.reset();
                cameraManager_->stop();
                cameraManager_.reset();
                ::setenv("LIBCAMERA_RPI_TUNING_FILE", derivedPath.c_str(), 1);
                setActiveTuningFile(derivedPath);
                derivedTuningApplied = true;
                std::cerr << "ApertarCore " << (settings.recordingFormat == RecordingFormat::Prores ? "ProRes colour: " : "cDNG preview colour: ")
                          << proresColorSpace(ispProfile) << " / " << proresGamma(ispProfile)
                          << " (ISP curve approximation)\n";
                continue;
            }
            break;
        }

        std::cerr << "ApertarCore tuning file: "
                  << (tuningPath.empty() ? "libcamera default" : tuningPath)
                  << (automaticTuning ? " (sensor default, " : " (custom, ")
                  << tuning::pipelineName(tuningPipeline) << ")"
                  << (settings.previewTdn ? std::string(" preview_tdn=on")
                                          : std::string(" preview_tdn=off active=") +
                                                (activeTuningFile().empty() ? std::string("libcamera default") : activeTuningFile()))
                  << "\n";

        sensorFamily_ = detectSensorFamily(camera_->id());
        settings_ = sanitizeSettingsForSensor(settings, sensorFamily_, monochromeSensor_);
        recordOpenedCamera(camera_->id());

        if (const int acquired = camera_->acquire(); acquired != 0) {
            if (acquired == -EBUSY && cameraIsSecondary(cameraSelection().value)) {
                std::cerr << "ApertarCore camera " << cameraSelection().value << ": " << cameraIdForLog(camera_)
                          << " is held by another process (EBUSY); exiting.\n";
                cameraport::busyExitRequested().store(true);
            }
            setError(error, "Failed to acquire camera " + cameraIdForLog(camera_) + ".");
            stop();
            return false;
        }
        acquired_ = true;

        CaptureSettings configuredSettings=settings;
        configuredSettings.previewExposureReference=exposureReference;
        if (!configureAndStart(configuredSettings, error)) {
            stop();
            return false;
        }

        return true;
#else
        (void)requestedSettings;
        setError(error, "ApertarCore was built without libcamera support.");
        return false;
#endif
    }

    bool hasPendingPhotoCaptures()
    {
#if APERTARCORE_HAS_LIBCAMERA
        std::lock_guard<std::mutex> lock(photoCaptureMutex_);
        return stillExposureActive_ || !pendingPhotoCaptures_.empty() ||
            photoFramesInFlight_.load(std::memory_order_acquire) || photoWriter_.busy() ||
            recordingStopInProgress_.load(std::memory_order_acquire) || h264Recorder_.finalizing();
#else
        return false;
#endif
    }

    MediaWriteStatus mediaWriteStatus()
    {
        std::lock_guard lock(mediaWriteEventMutex_);
        return {hasPendingPhotoCaptures(), mediaWriteRevision_};
    }

    void stop()
    {
#if APERTARCORE_HAS_LIBCAMERA
        {
            std::lock_guard lock(recordingFrameMutex_);
            recordingFramesEnabled_ = false;
            takePending_ = false;
            phaseLockReleasedForRamp_ = false;
        }
        running_ = false;

        if (camera_) {
            camera_->requestCompleted.disconnect(this, &CameraSession::requestComplete);
            if (started_)
                camera_->stop();
            if (longExposureTimingUsed_)
                resetStoppedSensorTiming();
        }

        {
            std::lock_guard<std::mutex> lock(controlsMutex_);
            pendingControls_.clear();
            phaseLock_.release(PhaseLockArmReason::Stream);
            phaseLockDurationUs_.reset();
            forgetPhaseLockStretch();
            phaseLockLineUs_ = 0.0;   // read again at the next stream start
        }
        setPrerollFps(0.0);   // a reconfigure ends a storage pre-roll's frame-rate override

        gyroRecorder_.stop();
        h264Recorder_.stop();
        proresRecorder_.stop();
        recorder_.stop();
        audioRecorder_.stop();
        photoWriter_.stop();
        bool cancelledStillExposure = false;
        {
            std::lock_guard<std::mutex> photoLock(photoCaptureMutex_);
            pendingPhotoCaptures_.clear();
            cancelledStillExposure = stillExposureActive_;
            stillExposureActive_ = false;
            restoreStillPreviewControls_ = false;
        }
        if (cancelledStillExposure)
            emitStillExposureEvent();
        emitMediaWriteState();
        unmapRawBuffers();
        unmapPreviewBuffers();
        started_ = false;
        requests_.clear();
        publishedPreviewSlots_.clear();
        cachedProresBuffers_.clear();
        cachedRawBuffers_.clear();
        allocator_.reset();
        previewStream_ = nullptr;
        h264Stream_ = nullptr;
        rawStream_ = nullptr;
        rawStreamInfo_ = {};
        configuration_.reset();

        if (camera_ && acquired_) {
            camera_->release();
            acquired_ = false;
        }
        camera_.reset();

        if (cameraManager_) {
            cameraManager_->stop();
            cameraManager_.reset();
        }
#endif
    }

    bool reconfigure(const CaptureSettings &settings, std::string *error, bool forPhoto = false)
    {
#if APERTARCORE_HAS_LIBCAMERA
        // Leaving photo mode restarts the stream: the phase lock's next arm reports the photo exit, not the restart.
        const bool photoModeExit = settings_.photoModeEnabled && !settings.photoModeEnabled;
        stop();
        if (photoModeExit) {
            std::lock_guard<std::mutex> lock(controlsMutex_);
            phaseLock_.release(PhaseLockArmReason::PhotoModeExit);
        }
        photoStreamOverride_ = forPhoto;
        return start(settings, error);
#else
        (void)settings;
        (void)error;
        (void)forPhoto;
        return true;
#endif
    }

    bool applyControls(const CaptureSettings &settings, std::string *error)
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (!camera_) {
            setError(error, "Camera is not open.");
            return false;
        }

        CaptureSettings sanitized = sanitizeSettingsForSensor(settings, sensorFamily_, monochromeSensor_);
        // Storage pre-roll: the sensor's own maximum, past the lossless-JPEG and ladder caps the sanitiser applies.
        if (const double prerollFps = prerollFpsOverride_.load(std::memory_order_acquire); prerollFps > 0.0)
            sanitized.fps = prerollFps;
        sanitized.whiteBalanceAvailable = !monochromeSensor_ && activeTuningHasCalibratedWhiteBalance();
        constrainExposureMetering(sanitized, exposureMeteringModes());
        longExposureTimingUsed_ |= sanitized.photoModeEnabled && sanitized.longExposureEnabled;

        bool fpsChanged = false;
        {
            std::unique_lock settingsLock(sessionSettingsMutex_);
            std::lock_guard<std::mutex> lock(controlsMutex_);
            pendingControls_ = controlsForSettings(sanitized,
                                                   sensorFamily_,
                                                   camera_->controls(),
                                                   Resolution{ configuredSensorWidth_, configuredSensorHeight_ },
                                                   camera_->properties(), monochromeSensor_);
            fpsChanged = std::fabs(settings_.fps - sanitized.fps) > 1e-9;
            if (fpsChanged || settings_.fpsPhaseLock != sanitized.fpsPhaseLock ||
                settings_.photoModeEnabled != sanitized.photoModeEnabled) {
                // The next arm reports why (the trace's arm=): the fps change once its grace has passed, a photo
                // mode exit, or the switch. A stretch already sent stays tracked: its request is still queued.
                phaseLock_.release(fpsChanged ? PhaseLockArmReason::FpsChange
                                   : settings_.photoModeEnabled != sanitized.photoModeEnabled ? PhaseLockArmReason::PhotoModeExit
                                   : PhaseLockArmReason::Enable);
                phaseLockDurationUs_.reset();
            }
            if (fpsChanged)
                noteFpsChange(settings_.fps, sanitized.fps, sanitized.shutterUs);
            settings_ = sanitized;
            vblankOnlyPins_ = sanitized.fpsPhaseLock && !sanitized.photoModeEnabled;
        }
        // A Speed Ramp take: its first fps change releases the phase lock until the take stops, so no arm pulls a
        // ramp's frames off their rate. The grace noteFpsChange started covers the frames before this is set.
        if (fpsChanged) {
            std::lock_guard lock(recordingFrameMutex_);
            if (takePending_ || recordingFramesEnabled_)
                phaseLockReleasedForRamp_ = true;
        }
        return true;
#else
        (void)settings;
        (void)error;
        return true;
#endif
    }

    bool startRecording(const std::string &mediaRoot,
                        const CaptureSettings &requestedSettings,
                        const AudioRecordingOptions &audioOptions,
                        const GyroRecordingOptions &gyroOptions,
                        std::string *error,
                        const TakeOptions &take = TakeOptions{})
    {
#if APERTARCORE_HAS_LIBCAMERA
        // The {cam} rule (design 6.2): with cam1 configured a template-made name always holds {cam}. The stored
        // template is not touched; only this take's copy is. A verbatim clip_name is used as it is.
        CaptureSettings settings = requestedSettings;
        if (take.clipName.empty() && take.twoCameras) {
            const auto parsed = apertar::clipname::parseForTwoCameras(settings.clipNameTemplate);
            if (!parsed.ok) {
                setError(error, parsed.error);
                return false;
            }
            settings.clipNameTemplate = apertar::clipname::ensureCamToken(settings.clipNameTemplate);
        }
        if (!take.clipName.empty() && !apertar::clipname::validVerbatimName(take.clipName)) {
            setError(error, apertar::clipname::kInvalidClipName);
            return false;
        }
        if (photoStreamOverride_ && !reconfigure(settings, error))
            return false;
        if (monochromeSensor_ && settings.recordingFormat == RecordingFormat::Mlv) {
            setError(error, "Monochrome MLV is not supported. Select cDNG or H.264 instead.");
            return false;
        }
        // takePending_ (design §6.2 step 5): this camera's take is decided, so the phase lock starts no stretch
        // from here on. Every failure below withdraws it; a take that opened its gate keeps it until its stop.
        { std::lock_guard lock(recordingFrameMutex_); takePending_ = true; }
        struct TakePendingGuard {
            CameraSession *session;
            ~TakePendingGuard() {
                std::lock_guard lock(session->recordingFrameMutex_);
                if (!session->recordingFramesEnabled_) {
                    session->takePending_ = false;
                    session->phaseLockReleasedForRamp_ = false;
                }
            }
        } withdrawOnFailure{this};
        // Timecode from the slot (design 6.3): with tc_offset_us every frame is stamped slot time + offset.
        const auto frameRate = recordingFrameRate(settings.fps);
        TimecodeSlot timecodeSlot;
        if (take.hasTcOffset)
            timecodeSlot = TimecodeSlot{take.tcOffsetUs, frameRate.first, frameRate.second};
        recordingClock_ = RecordingClock(timecodeSlot);
        h264Recorder_.setTimecodeSlot(timecodeSlot);
        proresRecorder_.setTimecodeSlot(timecodeSlot);
        takeSlotted_ = take.startUs > 0;
        takeRate_ = takeslots::Rate{frameRate.first, frameRate.second};
        takeStartUs_ = take.startUs;
        takeInfo_ = take.info;
        takeUnsyncedReason_ = take.unsyncedReason;
        firstRecordedTsUs_.store(0, std::memory_order_relaxed);
        lastRecordedTsUs_.store(0, std::memory_order_relaxed);
        unsyncedFromTsUs_.store(0, std::memory_order_relaxed);
        rampCountNumbering_ = false;
        rampSwitchFrame_ = -1;
        takeGateFrames_ = 0;
        testDropFrame_ = 0;
        if (const char *drop = std::getenv("APERTAR_TEST_DROP_FRAME"); drop && *drop) {   // test only (design 8, 2.3)
            char *end = nullptr;
            const long long n = std::strtoll(drop, &end, 10);
            if (end != drop && n > 0)
                testDropFrame_ = static_cast<uint64_t>(n);
        }
        recordingGapEstimate_ = 0;
        {
            std::lock_guard<std::mutex> lock(rampMutex_);
            rampEvents_.clear();
            rampEventsStamped_ = 0;
            recordingBaseFps_ = settings.fps;
            rampMinFps_ = settings.fps;
            rampMaxFps_ = settings.fps;
            rampFirstSensorUs_ = 0;
            rampFrameCount_ = 0;
        }
        rampStretchAudio_ = settings.fpsSpeedRamp && settings.fpsSpeedRampStretchAudio;
        pendingAudioStretch_.reset();
        rampFirstWallClockUs_ = 0;
        rampLastTimestampUs_ = 0;
        haveLastRecordingSensorTimestamp_ = false;
        lastRecordingSensorTimestampUs_ = 0;
        h264FrameCounter_.store(0, std::memory_order_relaxed);
        requeueFailures_ = 0;

        std::filesystem::path clipFolder;
        try {
            if (!take.clipName.empty()) {
                // A given name is the folder name, made exclusively: a folder that exists refuses the take.
                const std::filesystem::path root = mediaRootPath(mediaRoot);
                std::error_code ec;
                std::filesystem::create_directories(root, ec);
                clipFolder = root / take.clipName;
                ec.clear();
                if (!std::filesystem::create_directory(clipFolder, ec)) {
                    setError(error, ec ? "Could not create the clip folder: " + ec.message()
                                       : "A clip folder named " + take.clipName + " already exists.");
                    return false;
                }
            } else {
                clipFolder = DngRecordingQueue::reserveClipFolder(mediaRoot, settings, sensorFamilyName(sensorFamily_));
                std::filesystem::create_directories(clipFolder);
            }
        } catch (const std::exception &e) {
            setError(error, e.what());
            return false;
        }
        takeFolder_ = clipFolder;
        if (takeInfo_)
            takeInfo_->begin(clipFolder.filename().string());
        if (!takeUnsyncedReason_.empty())
            std::cerr << "ApertarCore take NOT SYNCED: " << takeUnsyncedReason_ << "\n";

        if (gyroOptions.enabled) {
            const std::string clipFolderString = clipFolder.string();
            if (clipFolderString.empty()) {
                setError(error, "Gyro recording requires a valid clip folder.");
                return false;
            }

            std::string gyroError;
            if (!gyroRecorder_.start(clipFolderString, gyroOptions, &gyroError)) {
                std::cerr << "ApertarCore gyro recording disabled for this clip: "
                          << (gyroError.empty() ? "unknown gyro startup failure" : gyroError)
                          << "\n";
            }
        }

        if (audioOptions.enabled) {
            const std::string clipFolderString = clipFolder.string();
            if (clipFolderString.empty()) {
                gyroRecorder_.stop();
                setError(error, "Audio recording requires a valid clip folder.");
                return false;
            }

            AudioRecordingOptions resolvedAudioOptions = audioOptions;
            resolvedAudioOptions.fps = settings.fps;
            resolvedAudioOptions.timecodeMode = settings.timecodeMode;
            resolvedAudioOptions.fpsRamp = settings.fpsSpeedRamp && !isProcessedVideoFormat(settings.recordingFormat);
            std::string audioError;
            if (!audioRecorder_.start(clipFolder, resolvedAudioOptions, audioLevelCallback_, &audioError, &recordingClock_)) {
                gyroRecorder_.stop();
                setError(error, "Audio recording could not start: " + audioError);
                return false;
            }
        }

        if (isProcessedVideoFormat(settings.recordingFormat)) {
            const bool proresFormat = settings.recordingFormat == RecordingFormat::Prores;
            const char *formatName = proresFormat ? "ProRes" : "H.264";
            libcamera::Stream *encodeStream = h264Stream_ ? h264Stream_ : previewStream_;
            if (!encodeStream) {
                audioRecorder_.stop();
                gyroRecorder_.stop();
                setError(error, std::string(formatName) + " recording requires an ISP encode stream.");
                return false;
            }

            const libcamera::StreamConfiguration &previewConfig = encodeStream->configuration();
            if (mappedPreviewBuffers_.empty()) {
                audioRecorder_.stop();
                gyroRecorder_.stop();
                setError(error, std::string(formatName) + " recording could not mmap preview buffers.");
                return false;
            }

            if (proresFormat) {
                if (!proresRecorder_.startAtFolder(clipFolder, settings, previewConfig.size.width,
                                                  previewConfig.size.height, error, mappedPreviewBuffers_.size())) {
                    audioRecorder_.stop(); gyroRecorder_.stop(); return false;
                }
                proresFrameCounter_.store(0, std::memory_order_relaxed);
            } else {
                if (!h264Recorder_.startAtFolder(clipFolder,
                                                 settings,
                                                 previewConfig.size.width,
                                                 previewConfig.size.height,
                                                 error, [this](int64_t timestampUs) {
                                                     audioRecorder_.observeVideoFrame(timestampUs, 0);
                                                 })) {
                    audioRecorder_.stop();
                    gyroRecorder_.stop();
                    return false;
                }
                h264FrameCounter_.store(0, std::memory_order_relaxed);
                if (audioOptions.enabled && !h264Recorder_.timestamped()) {
                    h264Recorder_.stop(); audioRecorder_.stop(); gyroRecorder_.stop();
                    setError(error, "Synchronized H.264 audio requires the libav backend; remove APERTAR_H264_BACKEND=pipe.");
                    return false;
                }
            }
            lastRecordingFormat_ = settings.recordingFormat;
            dropWarning_.reset();
            armRecordingGate(take);
            return true;
        }

        // The watcher's snapshot, not a fresh statvfs: this runs under the controller lock.
        recorder_.setMediaProfile(detectMediaProfile(cachedMediaSnapshotOrProbe(mediaRoot)));
        auto cdngLogTake = buildCdngLogTake(settings_, sensorFamily_, rawStreamInfo_.packing, rawStreamInfo_.bitDepth,
                                            rawStreamInfo_.unpackedBytesPerSample);
        // A Log take from a PiSP-compressed stream queues decoded 16-bit frames: twice the bytes of the stream's.
        recorder_.setFrameBytesHint(cdngLogTake && cdngLogTake->pisp
                                        ? static_cast<uint64_t>(rawStreamInfo_.width) * 2u * rawStreamInfo_.height
                                        : activeRawFrameBytes(rawStreamInfo_.stride, rawStreamInfo_.height) > 0
                                        ? activeRawFrameBytes(rawStreamInfo_.stride, rawStreamInfo_.height)
                                        : rawStreamInfo_.frameSize);
        recorder_.setCdngLog(std::move(cdngLogTake));
        if (!recorder_.startAtFolder(clipFolder, settings, error)) {
            audioRecorder_.stop();
            gyroRecorder_.stop();
            return false;
        }
        lastRecordingFormat_ = settings.recordingFormat;
        dropWarning_.reset();
        armRecordingGate(take);
        return true;
#else
        (void)mediaRoot;
        (void)requestedSettings;
        (void)audioOptions;
        (void)gyroOptions;
        (void)error;
        (void)take;
        return true;
#endif
    }

#if APERTARCORE_HAS_LIBCAMERA
    // Opens the frame gate. Without start_us the first frame is the first after now (as before); with it, the first
    // frame whose SensorTimestamp is at or after start_us, so the gate waits for the slot (design 6.2 step 5). A
    // stop_us given at the start is armed with the gate.
    void armRecordingGate(const TakeOptions &take)
    {
        std::lock_guard lock(recordingFrameMutex_);
        recordingStartBootUs_ = take.startUs > 0 ? take.startUs : clockMicroseconds(CLOCK_BOOTTIME);
        recordingStopBootUs_ = take.stopUs > 0 ? take.stopUs : 0;
        stopGateSeen_ = false;
        waitingForRecordingCadence_ = true;
        recordingFramesEnabled_ = true;
    }

    // record_stop with a stop_us (design 6.2): returns when the gate has seen a frame at or after stopUs, or when
    // CLOCK_BOOTTIME has passed stopUs + max(3 T, 100 ms) (the measured completion latency replaces the 100 ms
    // once T62's journal has it). A stopUs already past arms the stop and returns at once. The caller holds no lock
    // of the controller; the gate's own mutex is released while waiting. The frames after stopUs are requeued by the
    // gate, so the clip ends on slot k1 - 1.
    void waitForStopSlot(int64_t stopUs)
    {
        if (stopUs <= 0)
            return;
        std::unique_lock<std::mutex> lock(recordingFrameMutex_);
        if (!recordingFramesEnabled_)
            return;
        recordingStopBootUs_ = stopUs;
        stopGateSeen_ = false;
        const int64_t nowUs = clockMicroseconds(CLOCK_BOOTTIME);
        const double periodUs = takeRate_.valid() ? 1000000.0 * double(takeRate_.den) / double(takeRate_.num) : 40000.0;
        const int64_t graceUs = std::max<int64_t>(100000, static_cast<int64_t>(3.0 * periodUs));
        const int64_t waitUs = stopUs + graceUs - nowUs;
        if (nowUs >= stopUs) {
            std::cerr << "ApertarCore stop_us already past by " << (nowUs - stopUs) << " us: stopping at once\n";
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        const bool seen = stopGateCv_.wait_for(lock, std::chrono::microseconds(std::max<int64_t>(0, waitUs)),
                                               [this] { return stopGateSeen_ || !recordingFramesEnabled_; });
        std::cerr << "ApertarCore stop gate: " << (seen ? "frame at stop_us seen" : "timed out without a frame at stop_us")
                  << " after "
                  << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()
                  << " ms\n";
    }

    // The frame is recorded (or, for raw, numbered): the first one fixes the take's first slot.
    void noteFirstFrame(int64_t timestampUs)
    {
        if (timestampUs <= 0)
            return;
        int64_t expected = 0;
        if (!firstRecordedTsUs_.compare_exchange_strong(expected, timestampUs, std::memory_order_acq_rel))
            return;
        if (takeSlotted_ && takeInfo_)
            takeInfo_->firstSlot.store(takeslots::slotOfUs(timestampUs, takeRate_), std::memory_order_release);
    }

    // A Speed Ramp step was requested in this take (the events are cleared at its start).
    bool rampStepSeen()
    {
        std::lock_guard<std::mutex> lock(rampMutex_);
        return !rampEvents_.empty();
    }

    // slots.txt in the clip folder (a take with start_us), and the take's last slot for get_state.
    void finishTakeSlots(int64_t stopUs, bool mediumGone)
    {
        takeSlotted_ = false;   // once per take: a later stopRecording must not write it again
        const int64_t lastTs = lastRecordedTsUs_.load(std::memory_order_acquire);
        const int64_t firstTs = firstRecordedTsUs_.load(std::memory_order_acquire);
        takeslots::SlotLog log;
        log.rate = takeRate_;
        log.startUs = takeStartUs_;
        log.stopUs = stopUs;
        if (firstTs > 0)
            log.firstSlot = takeslots::slotOfUs(firstTs, takeRate_);
        if (lastTs > 0)
            log.lastSlot = takeslots::slotOfUs(lastTs, takeRate_);
        if (log.lastSlot && stopUs > 0) {
            const int64_t late = takeslots::framesLate(*log.lastSlot, takeslots::expectedLastSlot(stopUs, takeRate_));
            if (late > 0) {
                log.stoppedLateFrames = late;
                std::cerr << "ApertarCore take " << takeslots::stoppedLateLine(late) << " (stop_us=" << stopUs << ")\n";
            }
        }
        if (log.firstSlot && takeStartUs_ > 0) {
            const int64_t late = takeslots::framesLate(*log.firstSlot, takeslots::expectedFirstSlot(takeStartUs_, takeRate_));
            if (late > 0)
                std::cerr << "ApertarCore take started " << late << (late == 1 ? " frame" : " frames")
                          << " late (start_us=" << takeStartUs_ << ")\n";
        }
        if (!takeUnsyncedReason_.empty()) {
            log.unsynced = true;
            log.unsyncedReason = takeUnsyncedReason_;
        } else if (const int64_t from = unsyncedFromTsUs_.load(std::memory_order_acquire); from > 0) {
            log.unsynced = true;
            log.unsyncedReason = "Speed Ramp step";
            log.unsyncedFromSlot = takeslots::slotOfUs(from, takeRate_);
        }
        if (takeInfo_ && log.lastSlot)
            takeInfo_->lastSlot.store(*log.lastSlot, std::memory_order_release);
        std::cerr << "ApertarCore take slots: first=" << (log.firstSlot ? std::to_string(*log.firstSlot) : std::string("-"))
                  << " last=" << (log.lastSlot ? std::to_string(*log.lastSlot) : std::string("-"))
                  << (log.unsynced ? " NOT SYNCED" : "") << "\n";
        if (mediumGone || takeFolder_.empty())
            return;
        const std::string path = (takeFolder_ / "slots.txt").string();
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            std::cerr << "ApertarCore slots: could not write " << path << "\n";
            return;
        }
        out << takeslots::formatSlotsTxt(log);
    }
#else
    void waitForStopSlot(int64_t) {}
#endif

    // mediumGone: the recording medium is no longer there. Every recorder then
    // skips the finalisation that would reopen it (MLV header patch, H.264
    // rename, lossy drain, WAV finalise) so the stop cannot hang on a dead mount.
    void stopRecording(bool mediumGone = false)
    {
#if APERTARCORE_HAS_LIBCAMERA
        recordingStopInProgress_.store(true, std::memory_order_release);
        emitMediaWriteState();
        // Close the frame gate before finalizing audio, and wait for an in-flight
        // enqueue/observe pair. Video must not grow after the WAV endpoint is fixed.
        // takePending_ goes with the gate: the phase lock may stretch again, and a Speed Ramp's release ends.
        int64_t takeStopUs = 0;
        {
            std::lock_guard lock(recordingFrameMutex_);
            recordingFramesEnabled_ = false;
            takePending_ = false;
            phaseLockReleasedForRamp_ = false;
            takeStopUs = recordingStopBootUs_;
            recordingStopBootUs_ = 0;
            stopGateCv_.notify_all();
        }
        if (recordingGapEstimate_ > 0 || requeueFailures_ > 0) {
            std::cerr << "ApertarCore capture stats: "
                      << "dropped_gap_estimate=" << recordingGapEstimate_
                      << " requeue_failures=" << requeueFailures_
                      << "\n";
        }
        {
            std::lock_guard<std::mutex> lock(controlsMutex_);
            if (phaseLock_.pushes > 0 || phaseLock_.maxAbsErrorUs > 0.0)
                std::cerr << "ApertarCore phase-lock stats: max_abs_err_us=" << std::lround(phaseLock_.maxAbsErrorUs)
                          << " duration_pushes=" << phaseLock_.pushes << "\n";
            phaseLock_.resetTelemetry();
        }
        if (mediumGone)
            std::cerr << "ApertarCore recording stop: medium gone, finalisation that would reopen it is skipped\n";
        // On a dead medium every recorder that writes to it can block; time each
        // so the log shows which one held the stop.
        std::ostringstream stageTimes;
        auto timed = [&](const char *name, auto &&stopFn) {
            const auto started = std::chrono::steady_clock::now();
            stopFn();
            if (mediumGone)
                stageTimes << ' ' << name << '=' << std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count();
        };
        timed("gyro_ms", [&] { gyroRecorder_.stop(); });
        h264Recorder_.setMediumDead(mediumGone);
        timed("h264_ms", [&] { h264Recorder_.stop(); });
        h264Recorder_.setMediumDead(false);
        timed("raw_ms", [&] { recorder_.stop(mediumGone); });
        writeFpsRampLog(mediumGone);
        if (takeSlotted_)
            finishTakeSlots(takeStopUs, mediumGone);
        timed("prores_ms", [&] { proresRecorder_.stop(); });
        timed("audio_ms", [&] { audioRecorder_.stop(/*finalize=*/!mediumGone); });
        if (!mediumGone)
            launchAudioStretch();
        else
            pendingAudioStretch_.reset();
        if (mediumGone)
            std::cerr << "ApertarCore recording stop: dead-medium stages" << stageTimes.str() << "\n";
        haveLastRecordingSensorTimestamp_ = false;
        lastRecordingSensorTimestampUs_ = 0;
        h264FrameCounter_.store(0, std::memory_order_relaxed);
        if (!mediumGone)
            recorder_.syncToMedium();
        recordingStopInProgress_.store(false, std::memory_order_release);
        emitMediaWriteState();
#endif
    }

    // Storage pre-roll (CameraController::startStoragePreroll): the take's queue ignores the safety stop and its drops
    // are not shown as a warning. Both are cleared again before the next real take.
    void setPrerollTake(bool preroll)
    {
#if APERTARCORE_HAS_LIBCAMERA
        recorder_.setPrerollTake(preroll);
        dropWarning_.setMuted(preroll);
        if (preroll) {
            prerollFrames_.store(0, std::memory_order_relaxed);
            prerollFirstUs_.store(0, std::memory_order_relaxed);
            prerollLastUs_.store(0, std::memory_order_relaxed);
        }
        prerollMeasuring_.store(preroll, std::memory_order_release);
#else
        (void)preroll;
#endif
    }
    // Storage pre-roll frame rate: fps > 0 makes applyControls keep exactly that fps (no lossless/ladder clamp) and pins
    // {period, period}, or {period, period + 1} with the phase lock on (fix A), FrameDurationLimits on every request;
    // 0 ends both. Idempotent, callable at any time.
    void setPrerollFps(double fps)
    {
#if APERTARCORE_HAS_LIBCAMERA
        prerollFpsOverride_.store(fps > 0.0 ? fps : 0.0, std::memory_order_release);
        prerollPinUs_.store(fps > 0.0 ? static_cast<int64_t>(1000000.0 / fps) : 0, std::memory_order_release);
#else
        (void)fps;
#endif
    }
    // Waits until a completed frame reports a period within 3 % of 1/fps (the new rate is in effect), or, when the
    // pipeline reports no FrameDuration, until 6 more frames completed; at most timeoutMs. Returns true when seen.
    bool waitForFramePeriod(double fps, int timeoutMs, int64_t *lastPeriodUs)
    {
#if APERTARCORE_HAS_LIBCAMERA
        const double targetUs = 1000000.0 / std::max(1.0, fps);
        const uint64_t framesAtStart = completedFrames_.load(std::memory_order_acquire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        bool seen = false;
        while (true) {
            const int64_t periodUs = lastFramePeriodUs_.load(std::memory_order_acquire);
            if (lastPeriodUs) *lastPeriodUs = periodUs;
            const uint64_t done = completedFrames_.load(std::memory_order_acquire) - framesAtStart;
            if (periodUs > 0 && std::fabs(double(periodUs) - targetUs) <= targetUs * 0.03 && done >= 2) { seen = true; break; }
            if (periodUs <= 0 && done >= 6) { seen = true; break; }
            if (std::chrono::steady_clock::now() >= deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return seen;
#else
        (void)fps; (void)timeoutMs; (void)lastPeriodUs;
        return true;
#endif
    }
    // Frames the pre-roll take enqueued and the sensor timestamps (us) of the first and last of them.
    struct PrerollMeasure { uint64_t frames = 0; int64_t firstUs = 0; int64_t lastUs = 0; int64_t lastPeriodUs = 0; int64_t echoedUs = 0; };
    PrerollMeasure prerollMeasure() const
    {
        PrerollMeasure m;
#if APERTARCORE_HAS_LIBCAMERA
        m.frames = prerollFrames_.load(std::memory_order_acquire);
        m.firstUs = prerollFirstUs_.load(std::memory_order_relaxed);
        m.lastUs = prerollLastUs_.load(std::memory_order_relaxed);
        m.lastPeriodUs = lastFramePeriodUs_.load(std::memory_order_relaxed);
        m.echoedUs = lastEchoedMinUs_.load(std::memory_order_relaxed);
#endif
        return m;
    }
    std::string prerollClipFolder() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return recorder_.folderPath();
#else
        return {};
#endif
    }
    uint64_t prerollFramesWritten() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return recorder_.stats().written;
#else
        return 0;
#endif
    }
    uint64_t prerollFramesDropped() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return recorder_.stats().droppedQueueFull;
#else
        return 0;
#endif
    }

    bool capturePhoto(const std::string &mediaRoot,
                      const CaptureSettings &settings,
                      PhotoCaptureFormat format,
                      std::string *error,
                      const std::string &basePathOverride = {},
                      std::function<void()> onSaved = {}, unsigned count = 1)
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (!rawStream_) {
            if (!reconfigure(settings, error, true))
                return false;
            if (!rawStream_) {
                setError(error, "The camera could not configure a RAW stream for still capture.");
                return false;
            }
        }

        try {
            // Allocate names before taking the capture lock; filesystem access
            // must not hold up the camera callback.
            const bool bracket = usesStillBracketing(settings) && basePathOverride.empty();
            CaptureSettings captureSettings = settings;
            WhiteBalanceMeasurement lockedWb;
            std::optional<std::array<float, 9>> lockedCcm;
            float lockedGain = 0;
            std::array<uint32_t, 3> bracketTimes{};
            std::string bracketBase;
            if (bracket) {
                count = 3;
                uint32_t baseExposure = settings.shutterUs;
                {
                    std::lock_guard lock(whiteBalanceMutex_);
                    if (settings.shutterAuto) baseExposure = measuredExposureUs_;
                    lockedGain = measuredAnalogueGain_;
                    lockedWb = whiteBalanceMeasured_;
                    lockedCcm = measuredCcm_;
                }
                if (!baseExposure || !std::isfinite(lockedGain) || lockedGain <= 0 ||
                    (settings.whiteBalanceAuto && settings.whiteBalanceAvailable &&
                     (!lockedWb.valid() || !lockedWb.kelvin))) {
                    setError(error, "Wait for preview exposure and white balance to settle before bracketing.");
                    return false;
                }
                const auto times = stillBracketExposures(baseExposure, minimumStillExposureUs(), maximumStillExposureUs(), settings.bracketingEv);
                if (!times) {
                    setError(error, "The selected bracket EV offset exceeds the sensor's exposure limits (maximum 30s). Reduce the offset or change the base shutter.");
                    return false;
                }
                bracketTimes = *times;
                captureSettings.shutterAuto = captureSettings.isoAuto = false;
                captureSettings.longExposureEnabled = true;
                captureSettings.autofocusMode = AutofocusMode::Manual;
                if (settings.isoAuto) captureSettings.iso = uint32_t(std::lround(lockedGain * 100));
                if (settings.whiteBalanceAvailable) {
                    captureSettings.whiteBalanceAuto = false;
                    if (settings.whiteBalanceAuto) captureSettings.whiteBalanceKelvin = lockedWb.kelvin;
                }
                bracketBase = allocatePhotoBasePath(mediaRoot).string();
                longExposureTimingUsed_ = true;
            }
            std::deque<PendingPhotoCapture> burst;
            bool hasLongExposure = false;
            for (unsigned shot = 0; shot < count; ++shot) {
                PendingPhotoCapture pending;
                pending.basePath = bracket ? bracketBase + (shot == 0 ? "_BRm" : shot == 1 ? "_BR0" : "_BRp") : basePathOverride.empty()
                    ? allocatePhotoBasePath(mediaRoot).string() : basePathOverride;
                pending.settings = captureSettings;
                pending.bracket = bracket;
                if (bracket) {
                    pending.settings.shutterUs = bracketTimes[shot];
                    pending.lockedGain = lockedGain;
                    pending.lockedWb = lockedWb;
                    pending.lockedCcm = lockedCcm;
                }
                hasLongExposure |= needsLongStillExposure(pending.settings);
                pending.format = format;
                pending.onSaved = onSaved;
                pending.notifyCapture = count > 1;
                burst.push_back(std::move(pending));
            }
            bool notify = false;
            {
                std::lock_guard<std::mutex> lock(photoCaptureMutex_);
                if (stillExposureActive_ || !pendingPhotoCaptures_.empty() ||
                    photoFramesInFlight_.load(std::memory_order_acquire) || photoWriter_.busy()) {
                    setError(error, "Wait for the current capture to finish writing.");
                    return false;
                }
                if (pendingPhotoCaptures_.size() + count > maxPendingPhotoCaptures_) {
                    setError(error, "Too many pending photo captures.");
                    return false;
                }
                // Queue descriptors, not RAW frames; the normal bounded writer
                // consumes one distinct sensor frame for each shot.
                pendingPhotoCaptures_.insert(pendingPhotoCaptures_.end(),
                    std::make_move_iterator(burst.begin()), std::make_move_iterator(burst.end()));
                stillCaptureError_.clear();
                if (hasLongExposure && !stillExposureActive_) {
                    stillExposureActive_ = true;
                    stillExposureDeadline_ = std::chrono::steady_clock::now() + std::chrono::microseconds(pendingPhotoCaptures_.front().settings.shutterUs);
                    notify = true;
                }
            }
            emitMediaWriteState();
            if (notify) emitStillExposureEvent();
            return true;
        } catch (const std::exception &e) {
            setError(error, e.what());
            return false;
        }
#else
        (void)mediaRoot;
        (void)settings;
        (void)format;
        (void)error;
        (void)count;
        if (onSaved) onSaved();
        return true;
#endif
    }

    CaptureSettings currentSettings() const
    {
        std::shared_lock lock(sessionSettingsMutex_);
        return settings_;
    }

    bool exposureCompensationAvailable() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return camera_ && controlInfoHas(camera_->controls(), libcamera::controls::ExposureValue);
#else
        return false;
#endif
    }

    uint8_t exposureMeteringModes() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (!camera_) return 0;
        uint8_t modes = activeTuningExposureMeteringModes();
        const int32_t values[] = {libcamera::controls::MeteringCentreWeighted,
                                  libcamera::controls::MeteringSpot, libcamera::controls::MeteringMatrix};
        for (int i = 0; i < 3; ++i)
            if (!intControlSupportsValue(camera_->controls(), libcamera::controls::AeMeteringMode, values[i]))
                modes &= ~(1 << i);
        return modes;
#else
        return 0;
#endif
    }

    StillExposureStatus stillExposureStatus() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        std::lock_guard lock(photoCaptureMutex_);
        return {stillExposureActive_, stillExposureActive_ ? std::max(0.0,
            std::chrono::duration<double>(stillExposureDeadline_ - std::chrono::steady_clock::now()).count()) : 0.0};
#else
        return {};
#endif
    }

    std::string photoWriteError() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        std::lock_guard lock(photoCaptureMutex_);
        if (!stillCaptureError_.empty()) return stillCaptureError_;
        return photoWriter_.error();
#else
        return {};
#endif
    }

    bool monochromeSensor() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return monochromeSensor_;
#else
        return false;
#endif
    }

    uint32_t minimumStillExposureUs() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (camera_) {
            const auto info = camera_->controls().find(&libcamera::controls::ExposureTime);
            if (info != camera_->controls().end()) return uint32_t(std::max(1, info->second.min().get<int32_t>()));
        }
#endif
        return 1;
    }

    uint32_t maximumStillExposureUs() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (camera_) {
            const auto info = camera_->controls().find(&libcamera::controls::ExposureTime);
            if (info != camera_->controls().end())
                return std::min<uint32_t>(30'000'000, std::max(1, info->second.max().get<int32_t>()));
        }
#endif
        return 30'000'000;
    }

    std::string recordingError() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (const auto audioError = audioRecorder_.error(); !audioError.empty()) return audioError;
        if (lastRecordingFormat_ == RecordingFormat::H264) return h264Recorder_.error();
        if (lastRecordingFormat_ == RecordingFormat::Prores) return proresRecorder_.error();
        return recorder_.error();
#else
        return {};
#endif
    }

    // The class of the latched recorder failure (none while everything is fine).
    MediaFault recordingFault() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        if (lastRecordingFormat_ == RecordingFormat::H264 || lastRecordingFormat_ == RecordingFormat::Prores)
            return MediaFault::None;
        return recorder_.fault();
#else
        return MediaFault::None;
#endif
    }

    WhiteBalanceMeasurement measuredWhiteBalance() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        std::lock_guard<std::mutex> lock(whiteBalanceMutex_);
        return whiteBalanceMeasured_;
#else
        return {};
#endif
    }

    float measuredAnalogueGain() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        std::lock_guard<std::mutex> lock(whiteBalanceMutex_);
        return measuredAnalogueGain_;
#else
        return 0.0f;
#endif
    }

    SensorFamily sensorFamily() const
    {
        return sensorFamily_;
    }

    // Can the configured raw stream carry CineMate Log for these settings? The take's own test, quietly.
    bool cdngLogApplicable(const CaptureSettings &settings) const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return rawStreamInfo_.valid && rawStreamInfo_.supported &&
            planCdngLog(settings, sensorFamily_, rawStreamInfo_.packing, rawStreamInfo_.bitDepth,
                        rawStreamInfo_.unpackedBytesPerSample, false).has_value();
#else
        (void)settings;
        return false;
#endif
    }

    std::string activeTuningFile() const
    {
        std::lock_guard<std::mutex> lock(activeTuningMutex_);
        return activeTuningFile_;
    }

    mutable std::mutex activeTuningMutex_;
    std::string activeTuningFile_;   // what libcamera loads: the tuning file, its copy without tdn, or a derived colour file

    void setActiveTuningFile(const std::string &path)
    {
        std::lock_guard<std::mutex> lock(activeTuningMutex_);
        activeTuningFile_ = path;
    }

    SensorBinning sensorBinning() const
    {
#if APERTARCORE_HAS_LIBCAMERA
        return sensorBinning_;
#else
        return {};
#endif
    }

    // One autofocus scan on the next request: AfMode Auto and AfTrigger Start. libcamera's AF then holds the lens; a
    // later settings apply sends the operator's AF mode again (Manual: the lens stays where the scan left it).
    bool queueAutofocusOnce(std::string *error)
    {
#if APERTARCORE_HAS_LIBCAMERA && defined(LIBCAMERA_HAS_LIBCAMERA_VENDOR_CONTROLS_AF_MODE)
        if (!camera_) {
            *error = "Start the camera to focus.";
            return false;
        }
        const libcamera::ControlInfoMap &info = camera_->controls();
        if (!controlInfoHas(info, libcamera::controls::AfTrigger) ||
            !intControlSupportsValue(info, libcamera::controls::AfMode, libcamera::controls::AfModeAuto)) {
            *error = "Focus once needs a calibrated lens on the adapter when the camera starts; after a calibration, "
                     "it works from the next camera start.";
            return false;
        }
        std::lock_guard<std::mutex> lock(controlsMutex_);
        pendingControls_.set(libcamera::controls::AfMode, libcamera::controls::AfModeAuto);
        pendingControls_.set(libcamera::controls::AfTrigger, libcamera::controls::AfTriggerStart);
        return true;
#else
        *error = "This build has no libcamera autofocus controls.";
        return false;
#endif
    }

    // A manual focus move while libcamera's AF holds the lens: AfMode Manual and LensPosition (m^-1) on the next
    // request. AF writes its lens position to the board every frame, so this is the move that stays. A later settings
    // apply sends the AF mode setting again (Auto: the lens stays here until the next focus once).
    bool queueLensPosition(double inverseDistance)
    {
#if APERTARCORE_HAS_LIBCAMERA && defined(LIBCAMERA_HAS_LIBCAMERA_VENDOR_CONTROLS_AF_MODE)
        if (!camera_)
            return false;
        const libcamera::ControlInfoMap &info = camera_->controls();
        if (!controlInfoHas(info, libcamera::controls::LensPosition) ||
            !intControlSupportsValue(info, libcamera::controls::AfMode, libcamera::controls::AfModeManual))
            return false;
        std::lock_guard<std::mutex> lock(controlsMutex_);
        pendingControls_.set(libcamera::controls::AfMode, libcamera::controls::AfModeManual);
        pendingControls_.set(libcamera::controls::LensPosition, static_cast<float>(inverseDistance));
        return true;
#else
        (void)inverseDistance;
        return false;
#endif
    }

    PhaseLockStatus phaseLockStatus()
    {
#if APERTARCORE_HAS_LIBCAMERA
        std::lock_guard<std::mutex> lock(controlsMutex_);
        PhaseLockStatus status;
        status.active = phaseLock_.active;
        status.errorUs = lastPhaseErrorUs_;
        status.durationUs = phaseLockDurationUs_.value_or(0);
        status.pushes = phaseLock_.pushes;
        status.saturated = phaseLockSaturated_;
        status.locked = phaseLock_.locked;
        return status;
#else
        return {};
#endif
    }

private:
    static void setError(std::string *error, const std::string &message)
    {
        if (error)
            *error = message;
    }

#if APERTARCORE_HAS_LIBCAMERA
    void resetStoppedSensorTiming()
    {
        // Long VBLANK can raise a driver's minimum exposure. Restore its timing
        // only after streaming stops, before a new IPA caches those limits.
        const std::string cameraId = camera_->id();
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator("/sys/class/video4linux", ec)) {
            if (ec) break;
            const std::string node = entry.path().filename().string();
            if (node.rfind("v4l-subdev", 0) != 0) continue;
            const auto ofNode = std::filesystem::canonical(entry.path() / "device/of_node", ec);
            const bool matchesDeviceTree = !ec && ofNode.string() == "/sys/firmware/devicetree" + cameraId;
            ec.clear();
            std::ifstream nameFile(entry.path() / "name");
            std::string name;
            std::getline(nameFile, name);
            if (!matchesDeviceTree && name != cameraId) continue;

            const int fd = ::open(("/dev/" + node).c_str(), O_RDWR | O_CLOEXEC);
            if (fd < 0) break;
            bool reset = true;
            for (uint32_t id : {V4L2_CID_HBLANK, V4L2_CID_VBLANK, V4L2_CID_EXPOSURE}) {
                v4l2_query_ext_ctrl info{};
                info.id = id;
                if (::ioctl(fd, VIDIOC_QUERY_EXT_CTRL, &info) < 0 ||
                    (info.flags & (V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_DISABLED)))
                    continue;
                v4l2_control control{};
                control.id = id;
                control.value = static_cast<int32_t>(info.minimum);
                if (::ioctl(fd, VIDIOC_S_CTRL, &control) < 0) reset = false;
            }
            ::close(fd);
            if (reset) {
                longExposureTimingUsed_ = false;
                return;
            }
            break;
        }
        std::cerr << "ApertarCore could not reset stopped sensor timing after long exposure.\n";
    }

    // Q's line time H (design §7.3): (mode width + HBLANK) / PIXEL_RATE from this camera's own subdev, found by
    // of_node as resetStoppedSensorTiming finds it. HBLANK is the control's minimum: the lock's {d, d+1} pins keep
    // it there (fix A), whatever a {d, d} pin set before the lock came on. Read once per stream start, after the
    // mode is configured; 0 when a read fails, and the lock then pins whole microseconds. Logged only with the lock
    // on or APERTAR_PHASE_LOCK_LOG set.
    double readSensorLineUs()
    {
        const bool log = settings_.fpsPhaseLock || boolEnvValue("APERTAR_PHASE_LOCK_LOG", false);
        const std::string cameraId = camera_->id();
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator("/sys/class/video4linux", ec)) {
            if (ec) break;
            const std::string node = entry.path().filename().string();
            if (node.rfind("v4l-subdev", 0) != 0) continue;
            const auto ofNode = std::filesystem::canonical(entry.path() / "device/of_node", ec);
            const bool matchesDeviceTree = !ec && ofNode.string() == "/sys/firmware/devicetree" + cameraId;
            ec.clear();
            std::ifstream nameFile(entry.path() / "name");
            std::string name;
            std::getline(nameFile, name);
            if (!matchesDeviceTree && name != cameraId) continue;

            const int fd = ::open(("/dev/" + node).c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) break;
            v4l2_subdev_format format{};
            format.which = V4L2_SUBDEV_FORMAT_ACTIVE;
            format.pad = 0;
            v4l2_query_ext_ctrl hblank{};
            hblank.id = V4L2_CID_HBLANK;
            v4l2_ext_control pixelRate{};
            pixelRate.id = V4L2_CID_PIXEL_RATE;
            v4l2_ext_controls controls{};
            controls.which = V4L2_CTRL_WHICH_CUR_VAL;
            controls.count = 1;
            controls.controls = &pixelRate;
            const bool read = ::ioctl(fd, VIDIOC_SUBDEV_G_FMT, &format) == 0 &&
                              ::ioctl(fd, VIDIOC_QUERY_EXT_CTRL, &hblank) == 0 &&
                              ::ioctl(fd, VIDIOC_G_EXT_CTRLS, &controls) == 0;
            ::close(fd);
            if (!read || format.format.width == 0 || pixelRate.value64 <= 0)
                break;
            const double lineUs = (static_cast<double>(format.format.width) + static_cast<double>(hblank.minimum)) * 1e6 /
                                  static_cast<double>(pixelRate.value64);
            if (log)
                std::cerr << "ApertarCore phase-lock: line_ns=" << std::llround(lineUs * 1000.0)
                          << " width=" << format.format.width << " hblank_min=" << hblank.minimum
                          << " pixel_rate=" << pixelRate.value64 << " vmax_step=" << phaseLockVmaxStep() << "\n";
            return lineUs;
        }
        if (log)
            std::cerr << "ApertarCore phase-lock: no line time from the sensor subdev, the lock pins whole microseconds and lands "
                         "within 50 us\n";
        return 0.0;
    }

    bool configureAndStart(const CaptureSettings &settings, std::string *error)
    {
        capturePriorityAdjusted_ = false;
        CaptureSettings sanitized = sanitizeSettingsForSensor(settings, sensorFamily_, monochromeSensor_);
        sanitized.whiteBalanceAvailable = !monochromeSensor_ && activeTuningHasCalibratedWhiteBalance();
        constrainExposureMetering(sanitized, exposureMeteringModes());
        longExposureTimingUsed_ |= sanitized.photoModeEnabled && sanitized.longExposureEnabled;
        configuration_.reset();
        previewStream_ = nullptr;
        h264Stream_ = nullptr;
        rawStream_ = nullptr;
        rawStreamInfo_ = {};

        const std::vector<SensorModeSelection> sensorModes =
            sensorModeCandidatesForRequestedResolution(sensorFamily_,
                                                       sanitized.resolution,
                                                       sanitized.rawBitDepth);
        const bool proresMode = !sanitized.photoModeEnabled && sanitized.recordingFormat == RecordingFormat::Prores && !photoStreamOverride_;
        const bool processedYuvMode = !sanitized.photoModeEnabled && isProcessedVideoFormat(sanitized.recordingFormat) && !photoStreamOverride_;
        const bool hardwareH264Mode = processedYuvMode && !proresMode && recordingCapabilities().hardwareH264;
        const bool useDedicatedProcessedStream = processedYuvMode && (proresMode || !h264SingleYuvStream());
        // Clear HDR keeps the raw stream: libcamera's per-frame CPU passes (byte swap, raw stats) then run on
        // Core's CPU-cached raw buffers, not on uncached ones (94ac68d: about 4 fps on uncached buffers).
        const bool preferProcessedWithoutRaw = processedYuvMode && !h264KeepRawStream() && !sanitized.clearHdr;
        const std::array<bool, 2> rawStreamPreference = preferProcessedWithoutRaw
            ? std::array<bool, 2>{ false, true }
            : std::array<bool, 2>{ true, false };
        const bool allowAutoSensorConfigFallback = monochromeSensor_ || sensorFamily_ == SensorFamily::Imx294 ||
                                                   sensorFamily_ == SensorFamily::Imx577 ||
                                                   (sensorFamily_ == SensorFamily::Imx585 &&
                                                    sanitized.resolution.width == 3840 &&
                                                    isImx585LegacyCropResolution(sanitized.resolution));
        std::ostringstream rejectionLog;

        for (const SensorModeSelection &sensorMode : sensorModes) {
            for (const bool includeRawStream : rawStreamPreference) {
                // A failed YUV configuration must not silently add large RAW
                // buffers on memory-constrained VC4 boards. Explicit opt-in remains available.
                if (includeRawStream && hardwareH264Mode && preferProcessedWithoutRaw)
                    continue;
                if (!includeRawStream && !processedYuvMode)
                    continue;
                if (!includeRawStream && processedYuvMode && !preferProcessedWithoutRaw)
                    continue;

                for (bool useExplicitSensorConfig : { true, false }) {
                // Colour mode tables cannot describe a mono driver's native depths.
                if (useExplicitSensorConfig && monochromeSensor_)
                    continue;
                if (!useExplicitSensorConfig && !allowAutoSensorConfigFallback)
                    continue;

                std::vector<libcamera::StreamRole> roles;
                if (processedYuvMode) {
                    roles = proresMode
                        ? std::vector<libcamera::StreamRole>{libcamera::StreamRole::VideoRecording, libcamera::StreamRole::Viewfinder}
                        : useDedicatedProcessedStream
                        ? std::vector<libcamera::StreamRole>{
                              libcamera::StreamRole::Viewfinder,
                              libcamera::StreamRole::VideoRecording,
                          }
                        : std::vector<libcamera::StreamRole>{
                              libcamera::StreamRole::VideoRecording,
                          };
                    if (includeRawStream)
                        roles.push_back(libcamera::StreamRole::Raw);
                } else {
                    roles = {
                        // Keep the established Apertar RAW capture model unchanged:
                        // one main YUV monitoring stream plus one raw stream.
                        libcamera::StreamRole::VideoRecording,
                        libcamera::StreamRole::Raw,
                    };
                }

                std::unique_ptr<libcamera::CameraConfiguration> candidateConfig =
                    camera_->generateConfiguration(roles);
                const size_t rawStreamIndex = useDedicatedProcessedStream ? 2u : 1u;
                const size_t requiredStreamCount = includeRawStream
                    ? rawStreamIndex + 1u
                    : (processedYuvMode ? (useDedicatedProcessedStream ? 2u : 1u)
                                        : rawStreamIndex + 1u);
                if (!candidateConfig || candidateConfig->size() < requiredStreamCount) {
                    rejectionLog << sensorMode.rawResolution.toString()
                                 << " " << sensorMode.bitDepth << "-bit "
                                 << (includeRawStream ? "raw-stream=on " : "raw-stream=off ")
                                 << "rejected by generateConfiguration; ";
                    continue;
                }

                libcamera::StreamConfiguration &previewConfig = candidateConfig->at(proresMode ? 1 : 0);
                libcamera::StreamConfiguration *processedConfig = useDedicatedProcessedStream
                    ? &candidateConfig->at(proresMode ? 0 : 1)
                    : nullptr;
                libcamera::StreamConfiguration *rawConfig = includeRawStream
                    ? &candidateConfig->at(rawStreamIndex)
                    : nullptr;

                const libcamera::Size rawSize(sensorMode.rawResolution.width, sensorMode.rawResolution.height);
                const uint32_t requestedActiveRawHeight = activeRawHeightForConfiguredStream(sensorFamily_,
                                                                                              sanitized,
                                                                                              rawSize.width,
                                                                                              rawSize.height);
                Resolution activePreviewReference{
                    activeRawWidthForConfiguredStream(sensorFamily_, sanitized, rawSize.width, rawSize.height),
                    requestedActiveRawHeight > 0 ? requestedActiveRawHeight : rawSize.height,
                };
                if (!sanitized.photoModeEnabled && sanitized.recordingFormat == RecordingFormat::H264 && recordingCapabilities().hardwareH264) {
                    const auto [width, height] = h264EncodeBounds(activePreviewReference, sanitized);
                    activePreviewReference = {width, height};
                }
                const libcamera::Size previewSize = processedYuvMode && !useDedicatedProcessedStream
                    ? h264EncodeSizeForSensorMode(activePreviewReference, sanitized)
                    : previewSizeForSensorMode(activePreviewReference);
                const unsigned int configuredBufferCount = proresMode ? proresCameraBufferCount() : processedYuvMode
                    ? h264CameraBufferCount()
                    : rawCameraBufferCount(sanitized.clearHdr);

                previewConfig.pixelFormat = libcamera::formats::YUV420;
                previewConfig.size = previewSize;
                previewConfig.size.alignDownTo(2, 2);
                previewConfig.bufferCount = configuredBufferCount;
                previewConfig.colorSpace = libcamera::ColorSpace::Rec709;

                if (processedConfig) {
                    // DRM names are most-significant-component first: BGR161616
                    // produces little-endian R,G,B samples, as the converter expects.
                    processedConfig->pixelFormat = proresMode ? libcamera::PixelFormat::fromString("BGR161616")
                        : libcamera::formats::YUV420;
                    processedConfig->size = h264EncodeSizeForSensorMode(activePreviewReference, sanitized);
                    processedConfig->size.alignDownTo(2, 2);
                    processedConfig->bufferCount = configuredBufferCount;
                    processedConfig->colorSpace = libcamera::ColorSpace::Rec709;
                }

                if (rawConfig) {
                    if (monochromeSensor_) {
                        const auto preferred = sensorMode.bitDepth == 8 ? libcamera::formats::R8
                            : sensorMode.bitDepth == 10 ? libcamera::formats::R10_CSI2P
                            : sensorMode.bitDepth == 12 ? libcamera::formats::R12_CSI2P
                            : libcamera::formats::R16;
                        const auto formats = rawConfig->formats().pixelformats();
                        if (std::find(formats.begin(), formats.end(), preferred) != formats.end())
                            rawConfig->pixelFormat = preferred;
                    } else
                        rawConfig->pixelFormat = sensorMode.rawPixelFormat;
                    rawConfig->size = rawSize;
                    rawConfig->bufferCount = configuredBufferCount;
                }

                if (useExplicitSensorConfig) {
                    candidateConfig->sensorConfig = libcamera::SensorConfiguration();
                    candidateConfig->sensorConfig->outputSize = rawSize;
                    candidateConfig->sensorConfig->bitDepth = sensorMode.bitDepth;
                } else {
                    candidateConfig->sensorConfig.reset();
                }

                if (sensorFamily_ == SensorFamily::Imx294 ||
                    sensorFamily_ == SensorFamily::Imx577 ||
                    (sensorFamily_ == SensorFamily::Imx585 && sanitized.rawBitDepth == 10)) {
                    std::cerr << "ApertarCore trying " << sensorFamilyName(sensorFamily_) << " mode "
                              << sensorMode.rawResolution.toString()
                              << " " << sensorMode.bitDepth << "-bit"
                              << " format=" << sensorMode.rawPixelFormat.toString()
                              << (includeRawStream ? " raw-stream=on" : " raw-stream=off")
                              << " sensorConfig=" << (useExplicitSensorConfig ? "explicit" : "auto")
                              << "\n";
                }

                libcamera::CameraConfiguration::Status validation = candidateConfig->validate();
                if (validation == libcamera::CameraConfiguration::Invalid) {
                    rejectionLog << sensorMode.rawResolution.toString()
                                 << " " << sensorMode.bitDepth << "-bit "
                                 << (includeRawStream ? "raw-stream=on " : "raw-stream=off ")
                                 << (useExplicitSensorConfig ? "explicit" : "auto")
                                 << " rejected by validate; ";
                    continue;
                }

                if (proresMode && (!processedConfig ||
                    processedConfig->pixelFormat != libcamera::PixelFormat::fromString("BGR161616") ||
                    processedConfig->size.width != sanitized.resolution.width ||
                    processedConfig->size.height != sanitized.resolution.height)) {
                    rejectionLog << "ProRes requires native RGB48 ISP output at the selected resolution; ";
                    continue;
                }

                if (camera_->configure(candidateConfig.get()) != 0) {
                    rejectionLog << sensorMode.rawResolution.toString()
                                 << " " << sensorMode.bitDepth << "-bit "
                                 << (includeRawStream ? "raw-stream=on " : "raw-stream=off ")
                                 << (useExplicitSensorConfig ? "explicit" : "auto")
                                 << " rejected by configure; ";
                    continue;
                }

                if (includeRawStream &&
                    (sensorFamily_ == SensorFamily::Imx477 || sensorFamily_ == SensorFamily::Imx577 ||
                     sensorFamily_ == SensorFamily::Imx294 ||
                     (sensorFamily_ == SensorFamily::Imx585 && !monochromeSensor_ && !useExplicitSensorConfig))) {
                    const libcamera::StreamConfiguration &candidateRawConfig =
                        candidateConfig->at(rawStreamIndex);
                    const bool invalidReadout = sensorFamily_ == SensorFamily::Imx294
                        ? candidateRawConfig.size != rawSize
                        : candidateRawConfig.size.width != sanitized.resolution.width ||
                          candidateRawConfig.size.height < sanitized.resolution.height;
                    if (invalidReadout) {
                        rejectionLog << sensorMode.rawResolution.toString()
                                     << " " << sensorMode.bitDepth << "-bit "
                                     << (includeRawStream ? "raw-stream=on " : "raw-stream=off ")
                                     << (useExplicitSensorConfig ? "explicit" : "auto")
                                     << " adjusted to too-small stream "
                                     << candidateRawConfig.size.toString()
                                     << " for requested crop "
                                     << sanitized.resolution.toString()
                                     << "; ";
                        continue;
                    }
                }

                if (sensorFamily_ == SensorFamily::Imx585 && !monochromeSensor_ && useExplicitSensorConfig) {
                    // Configured explicitly, a colour IMX585 driver must hand over exactly the mode asked
                    // for: raw size, bit depth, and a ScalerCropMaximum of active size x binning (the
                    // window the driver reports in native pixels). A mode it adjusted is refused.
                    std::string adjusted;
                    if (includeRawStream) {
                        const libcamera::StreamConfiguration &candidateRawConfig =
                            candidateConfig->at(rawStreamIndex);
                        RawBitDepth depth;
                        PixelPacking packing;
                        BayerPattern pattern;
                        if (candidateRawConfig.size != rawSize)
                            adjusted = "raw size " + candidateRawConfig.size.toString();
                        else if (!sanitized.clearHdr) {     // Clear HDR 12-bit reads out linear 16-bit samples
                            // The Pi 5 turns the requested CSI2P format into PISP_COMP1, which reports 16 bits
                            // whatever the sensor reads out: take the sensor's own depth then.
                            if (candidateConfig->sensorConfig) {
                                if (candidateConfig->sensorConfig->bitDepth != sensorMode.bitDepth)
                                    adjusted = "bit depth " + std::to_string(candidateConfig->sensorConfig->bitDepth);
                            } else if (formatToRawView(candidateRawConfig.pixelFormat, &depth, &packing, &pattern) &&
                                       packing != PixelPacking::PispCompressed1 &&
                                       static_cast<uint32_t>(rawBitDepthValue(depth)) != sensorMode.bitDepth) {
                                adjusted = "bit depth " + std::to_string(rawBitDepthValue(depth));
                            }
                        }
                    }
                    const auto imx585Class = apertar::imx585::classFor(sensorMode.bitDepth, sanitized.clearHdr);
                    const auto *imx585Row = apertar::imx585::find(imx585Class, sanitized.resolution.width,
                                                                  sanitized.resolution.height, 0);
                    const auto cropMaximum = camera_->properties().get(libcamera::properties::ScalerCropMaximum);
                    // A driver that reports its crop as the output size gives no window to compare.
                    if (adjusted.empty() && imx585Row && cropMaximum && cropMaximum->size() != rawSize) {
                        const uint32_t binning = imx585Row->binned ? 2u : 1u;
                        if (cropMaximum->width != imx585Row->width * binning ||
                            cropMaximum->height != imx585Row->height * binning)
                            adjusted = "scaler crop maximum " + cropMaximum->toString();
                    }
                    if (!adjusted.empty()) {
                        rejectionLog << sensorMode.rawResolution.toString()
                                     << " " << sensorMode.bitDepth << "-bit "
                                     << (includeRawStream ? "raw-stream=on " : "raw-stream=off ")
                                     << "adjusted by the driver (" << adjusted << ") for "
                                     << sanitized.resolution.toString() << "; ";
                        continue;
                    }
                }

                if (sensorFamily_ == SensorFamily::Imx283) {
                    // Explicit configuration only: the driver must deliver exactly the requested transport frame
                    // at the requested bit depth. A different size would put the optical black in the picture.
                    const bool sensorConfigExact = candidateConfig->sensorConfig &&
                        candidateConfig->sensorConfig->outputSize == rawSize &&
                        candidateConfig->sensorConfig->bitDepth == sensorMode.bitDepth;
                    bool rawExact = true;
                    if (includeRawStream) {
                        const libcamera::StreamConfiguration &candidateRawConfig = candidateConfig->at(rawStreamIndex);
                        RawBitDepth configuredDepth{};
                        PixelPacking configuredPacking{};
                        BayerPattern configuredPattern;
                        // On the Pi 5 the pipeline turns the requested SRGGB10/12_CSI2P into RGGB_PISP_COMP1, which
                        // formatToRawView reports as 16-bit: the stream depth says nothing about the sensor mode
                        // there (sensorConfig->bitDepth above pins it).
                        rawExact = candidateRawConfig.size == rawSize &&
                            formatToRawView(candidateRawConfig.pixelFormat, &configuredDepth, &configuredPacking,
                                            &configuredPattern) &&
                            (configuredPacking == PixelPacking::PispCompressed1 ||
                             static_cast<uint32_t>(rawBitDepthValue(configuredDepth)) == sensorMode.bitDepth);
                    }
                    if (!sensorConfigExact || !rawExact) {
                        rejectionLog << sensorMode.rawResolution.toString()
                                     << " " << sensorMode.bitDepth << "-bit "
                                     << (includeRawStream ? "raw-stream=on " : "raw-stream=off ")
                                     << "adjusted by the pipeline (not the exact IMX283 mode); ";
                        continue;
                    }
                }

                configuration_ = std::move(candidateConfig);
                previewStream_ = configuration_->at(proresMode ? 1 : 0).stream();
                h264Stream_ = useDedicatedProcessedStream ? configuration_->at(proresMode ? 0 : 1).stream() : nullptr;
                rawStream_ = includeRawStream ? configuration_->at(rawStreamIndex).stream() : nullptr;

                const libcamera::StreamConfiguration *configuredRaw = includeRawStream
                    ? &configuration_->at(rawStreamIndex)
                    : nullptr;
                dngModel_ = sensorMode.dngModel;
                warnedUnsupportedRaw_ = false;

                const uint32_t configuredRawWidth = configuredRaw ? configuredRaw->size.width : rawSize.width;
                const uint32_t configuredRawHeight = configuredRaw ? configuredRaw->size.height : rawSize.height;
                const uint32_t activeRawWidth = activeRawWidthForConfiguredStream(sensorFamily_, sanitized,
                                                                                  configuredRawWidth, configuredRawHeight);
                const uint32_t activeRawHeight = activeRawHeightForConfiguredStream(sensorFamily_,
                                                                                    sanitized,
                                                                                    configuredRawWidth,
                                                                                    configuredRawHeight);
                configuredSensorWidth_ = configuredRawWidth;
                configuredSensorHeight_ = configuredRawHeight;
                sensorBinning_ = binningFromProperties(camera_->properties(), configuredRawWidth);

                rawStreamInfo_ = {};
                if (configuredRaw) {
                    rawStreamInfo_.valid = true;
                    rawStreamInfo_.width = activeRawWidth;
                    rawStreamInfo_.height = activeRawHeight;
                    rawStreamInfo_.stride = configuredRaw->stride;
                    rawStreamInfo_.activeTopRows = activeRawTopRowsForConfiguredStream(sensorFamily_,
                                                                                       sanitized,
                                                                                       configuredRaw->size.width,
                                                                                       configuredRaw->size.height);
                    rawStreamInfo_.frameSize = static_cast<size_t>(configuredRaw->frameSize);
                    rawStreamInfo_.formatName = configuredRaw->pixelFormat.toString();
                    rawStreamInfo_.supported = formatToRawView(configuredRaw->pixelFormat,
                                                               &rawStreamInfo_.bitDepth,
                                                               &rawStreamInfo_.packing,
                                                               &rawStreamInfo_.pattern);
                    if (rawStreamInfo_.supported)
                        monochromeSensor_ = rawStreamInfo_.pattern == BayerPattern::Monochrome;
                    sanitized.whiteBalanceAvailable = !monochromeSensor_ && activeTuningHasCalibratedWhiteBalance();
                    if (rawStreamInfo_.supported) {
                        rawStreamInfo_.transportBitDepth = rawStreamInfo_.bitDepth;
                        if (rawStreamInfo_.packing == PixelPacking::Unpacked) {
                            rawStreamInfo_.unpackedBytesPerSample =
                                unpackedBytesPerSampleForTransport(rawStreamInfo_.transportBitDepth);
                        }
                        rawStreamInfo_.activeLeftBytes = activeRawLeftBytes(
                            activeRawLeftPixelsForConfiguredStream(sensorFamily_, sanitized,
                                                                   configuredRawWidth, configuredRawHeight),
                            rawStreamInfo_.packing, rawStreamInfo_.transportBitDepth,
                            rawStreamInfo_.unpackedBytesPerSample);

                        const RawBitDepth requestedStorageBitDepth = storageRawBitDepthForSettings(sanitized);
                        if (rawStreamInfo_.packing == PixelPacking::PispCompressed1) {
                            rawStreamInfo_.bitDepth = requestedStorageBitDepth;
                        } else if (rawStreamInfo_.packing == PixelPacking::Unpacked &&
                                   rawStreamInfo_.transportBitDepth == RawBitDepth::Bits16 &&
                                   requestedStorageBitDepth != RawBitDepth::Bits16) {
                            rawStreamInfo_.bitDepth = requestedStorageBitDepth;
                            rawStreamInfo_.unpackedBytesPerSample = 2u;
                        }
                    }
                }

                CaptureSettings effectiveSettings = sanitized;
                if (monochromeSensor_ && configuredRaw && rawStreamInfo_.supported && !processedYuvMode)
                    effectiveSettings.rawBitDepth = rawBitDepthValue(rawStreamInfo_.bitDepth);
                effectiveSettings.resolution = Resolution{
                    activeRawWidth,
                    activeRawHeight,
                };
                const double maxFps = maximumSupportedFpsForResolution(sensorFamily_,
                                                                       effectiveSettings.resolution,
                                                                       effectiveSettings.rawBitDepth,
                                                                       effectiveSettings.clearHdr);
                if (effectiveSettings.fps > maxFps)
                    effectiveSettings.fps = maxFps;
                settings_ = effectiveSettings;

                std::cerr << "ApertarCore camera configured: sensor="
                          << sensorFamilyName(sensorFamily_)
                          << " binning=" << sensorBinning_.factor << "(" << sensorBinning_.source << ")"
                          << " raw=" << effectiveSettings.resolution.toString()
                          << " preview=" << previewStream_->configuration().size.toString();
                if (configuredRaw) {
                    std::cerr << " stream=" << configuredRaw->size.toString()
                              << " format=" << configuredRaw->pixelFormat.toString()
                              << " stride=" << configuredRaw->stride
                              << " storage_bits=" << rawBitDepthValue(rawStreamInfo_.bitDepth)
                              << " packing=" << pixelPackingName(rawStreamInfo_.packing);
                    if (rawStreamInfo_.transportBitDepth != rawStreamInfo_.bitDepth)
                        std::cerr << " transport_bits=" << rawBitDepthValue(rawStreamInfo_.transportBitDepth);
                    if (rawStreamInfo_.packing == PixelPacking::Unpacked &&
                        rawStreamInfo_.unpackedBytesPerSample > 0u) {
                        std::cerr << " container_bytes="
                                  << static_cast<unsigned int>(rawStreamInfo_.unpackedBytesPerSample);
                    }
                } else {
                    std::cerr << " raw_stream=off";
                }
                if (h264Stream_) {
                    std::cerr << (proresMode ? " prores=" : " h264=")
                              << h264Stream_->configuration().size.toString()
                              << "-" << h264Stream_->configuration().pixelFormat.toString();
                }
                else if (processedYuvMode)
                    std::cerr << " h264="
                              << previewStream_->configuration().size.toString()
                              << " single-yuv-stream";
                std::cerr << "\n";
                break;
            }

            if (configuration_)
                break;
            }

            if (configuration_)
                break;
        }

        if (!configuration_) {
            setError(error, rejectionLog.str().empty()
                                ? "libcamera rejected the requested camera configuration."
                                : ("libcamera rejected camera configurations: " + rejectionLog.str()));
            return false;
        }

        if (!previewStream_ || (!processedYuvMode && !rawStream_)) {
            setError(error, "Configured camera streams are missing.");
            return false;
        }

        recorder_.clearRawPool();
        allocator_ = std::make_unique<libcamera::FrameBufferAllocator>(camera_);
        const bool cachedProres = !settings_.photoModeEnabled && settings_.recordingFormat == RecordingFormat::Prores && allocateCachedProresBuffers();
        // Clear HDR delivers unpacked 16-bit raw. libcamera byte-swaps it and computes
        // raw stats on the CPU every frame, which is too slow on the CFE's uncached buffers.
        const bool cachedRaw = rawStream_ && recordingCapabilities().rawCompression &&
            (rawStreamInfo_.packing == PixelPacking::PispCompressed1 ||
             (settings_.clearHdr && rawStreamInfo_.packing == PixelPacking::Unpacked)) &&
            boolEnvValue("APERTAR_RAW_CACHED_DMABUF", true) &&
            allocateCachedBuffers(rawStream_, cachedRawBuffers_, "RAW");
        if (allocator_->allocate(previewStream_) < 0 ||
            (h264Stream_ && h264Stream_ != previewStream_ && !cachedProres && allocator_->allocate(h264Stream_) < 0) ||
            (rawStream_ && !cachedRaw && allocator_->allocate(rawStream_) < 0)) {
            setError(error, "Failed to allocate libcamera frame buffers.");
            return false;
        }

        if (rawStream_ && !mapRawBuffers(error))
            return false;

        if (processedYuvMode) {
            std::string previewMapError;
            if (!mapPreviewBuffers(&previewMapError)) {
                std::cerr << "ApertarCore processed video stream mapping unavailable: "
                          << (previewMapError.empty() ? "unknown mapping failure" : previewMapError)
                          << "\n";
            }
        }

        if (!makeRequests(error))
            return false;
        // Raw frames are copied on a recorder worker; the worker gives the request
        // back here. Hold at most buffers-2 so the CFE always has two queued.
        recorder_.setRequestRelease([this](libcamera::Request *request) {
            std::shared_lock settingsLock(sessionSettingsMutex_);
            if (!running_.load())
                return;
            requeueRequest(request);
        }, static_cast<size_t>(std::max(1, static_cast<int>(rawCameraBufferCount(settings_.clearHdr)) - 2)));
        recorder_.setFrameQueued([this](int64_t timestampUs, int64_t frameDurationUs) {
            audioRecorder_.observeVideoFrame(static_cast<uint64_t>(std::max<int64_t>(0, timestampUs)), frameDurationUs);
        });

        libcamera::ControlList initialControls = controlsForSettings(settings_,
                                                                     sensorFamily_,
                                                                     camera_->controls(),
                                                                     Resolution{ configuredSensorWidth_, configuredSensorHeight_ },
                                                              camera_->properties(), monochromeSensor_);
        if (const auto maximum = camera_->properties().get(libcamera::properties::ScalerCropMaximum)) {
            const auto applied = initialControls.get(libcamera::controls::ScalerCrop);
            std::cerr << "ApertarCore preview crop: native_max=" << maximum->toString()
                      << " applied=" << (applied ? applied->toString() : "pipeline-default") << '\n';
        }
        // Phase lock: Q's line time for this mode, and the start controls' pin, which every initial request runs
        // with, so the stretch can count the frames already decided from the first frame on.
        const double lineUs = readSensorLineUs();
        {
            std::lock_guard<std::mutex> lock(controlsMutex_);
            phaseLockLineUs_ = lineUs;
            vblankOnlyPins_ = settings_.fpsPhaseLock && !settings_.photoModeEnabled;
            forgetPhaseLockStretch();
            const auto limits = initialControls.get(libcamera::controls::FrameDurationLimits);
            phaseLockSentPeriodNs_ = limits && limits->size() == 2 ? pinPeriodNs((*limits)[0], (*limits)[1]) : 0;
            phaseLockRequestPeriodNs_.assign(requests_.size(), phaseLockSentPeriodNs_);
            phaseLockCompletedNs_.fill(phaseLockSentPeriodNs_);
        }
        if (camera_->start(&initialControls) != 0) {
            setError(error, "Failed to start libcamera capture.");
            return false;
        }
        started_ = true;
        running_ = true;

        camera_->requestCompleted.connect(this, &CameraSession::requestComplete);

        for (const auto &request : requests_) {
            if (camera_->queueRequest(request.get()) < 0) {
                setError(error, "Failed to queue an initial camera request.");
                running_ = false;
                camera_->stop();
                started_ = false;
                return false;
            }
        }

        return true;
    }

    const std::vector<std::unique_ptr<libcamera::FrameBuffer>> &processedBuffers(libcamera::Stream *stream)
    {
        if (stream == h264Stream_ && !cachedProresBuffers_.empty())
            return cachedProresBuffers_;
        return allocator_->buffers(stream);
    }

    bool allocateCachedProresBuffers()
    {
        cachedProresBuffers_.clear();
        const char *enabled = std::getenv("APERTAR_PRORES_CACHED_DMABUF");
        if ((enabled && std::atoi(enabled) == 0) || !h264Stream_)
            return false;
        return allocateCachedBuffers(h264Stream_, cachedProresBuffers_, "ProRes");
    }

    bool allocateCachedBuffers(libcamera::Stream *stream,
                               std::vector<std::unique_ptr<libcamera::FrameBuffer>> &buffers,
                               const char *label)
    {
        buffers.clear();
        const auto &config = stream->configuration();
        if (!config.frameSize) return false;
        for (const char *heap : {"/dev/dma_heap/vidbuf_cached", "/dev/dma_heap/linux,cma"}) {
            const int heapFd = ::open(heap, O_RDWR | O_CLOEXEC);
            if (heapFd < 0) continue;
            for (unsigned i = 0; i < config.bufferCount; ++i) {
                dma_heap_allocation_data allocation{};
                allocation.len = config.frameSize;
                allocation.fd_flags = O_CLOEXEC | O_RDWR;
                if (::ioctl(heapFd, DMA_HEAP_IOCTL_ALLOC, &allocation) < 0) break;
                std::vector<libcamera::FrameBuffer::Plane> planes(1);
                planes[0].fd = libcamera::SharedFD(libcamera::UniqueFD(static_cast<int>(allocation.fd)));
                planes[0].offset = 0;
                planes[0].length = config.frameSize;
                buffers.push_back(std::make_unique<libcamera::FrameBuffer>(planes));
            }
            ::close(heapFd);
            if (buffers.size() == config.bufferCount) {
                std::cerr << "ApertarCore " << label << " buffers: CPU-cached heap=" << heap
                          << " count=" << config.bufferCount << " frame_bytes=" << config.frameSize << "\n";
                return true;
            }
            buffers.clear();
        }
        std::cerr << "ApertarCore " << label << " cached DMA allocation unavailable; using libcamera buffers\n";
        return false;
    }

    static bool syncCpuReadBuffer(int fd, bool begin) { return dmabufCpuSync(fd, begin); }

    const std::vector<std::unique_ptr<libcamera::FrameBuffer>> &rawBuffers()
    {
        return cachedRawBuffers_.empty() ? allocator_->buffers(rawStream_) : cachedRawBuffers_;
    }

    bool copyRawBytes(libcamera::FrameBuffer *buffer, uint8_t *destination,
                      const uint8_t *source, size_t size)
    {
        const int fd = cachedRawBuffers_.empty() ? -1 : buffer->planes().front().fd.get();
        if (fd >= 0 && !syncCpuReadBuffer(fd, true)) return false;
        std::memcpy(destination, source, size);
        return fd < 0 || syncCpuReadBuffer(fd, false);
    }

    bool makeRequests(std::string *error)
    {
        const auto &previewBuffers = allocator_->buffers(previewStream_);
        const auto *rawBuffers = rawStream_ ? &this->rawBuffers() : nullptr;
        const auto *h264Buffers = (h264Stream_ && h264Stream_ != previewStream_)
            ? &processedBuffers(h264Stream_)
            : nullptr;
        const bool processedYuvMode = !settings_.photoModeEnabled && isProcessedVideoFormat(settings_.recordingFormat);
        // One request per buffer: a buffer without a request can never reach the CFE.
        const size_t activeRequestLimit = processedYuvMode && settings_.recordingFormat == RecordingFormat::Prores ? proresCameraBufferCount()
            : processedYuvMode ? h264CameraBufferCount() : rawCameraBufferCount(settings_.clearHdr);
        size_t requestCount = std::min<size_t>(previewBuffers.size(), activeRequestLimit);
        if (rawBuffers)
            requestCount = std::min(requestCount, rawBuffers->size());
        if (h264Buffers)
            requestCount = std::min(requestCount, h264Buffers->size());

        if (requestCount == 0) {
            setError(error, "No frame buffers were allocated.");
            return false;
        }

        requests_.clear();
        publishedPreviewSlots_.clear();
        requests_.reserve(requestCount);

        for (size_t i = 0; i < requestCount; ++i) {
            std::unique_ptr<libcamera::Request> request = camera_->createRequest(i);
            if (!request) {
                setError(error, "Failed to create a libcamera request.");
                return false;
            }

            if (request->addBuffer(previewStream_, previewBuffers[i].get()) < 0 ||
                (h264Buffers && request->addBuffer(h264Stream_, (*h264Buffers)[i].get()) < 0) ||
                (rawBuffers && request->addBuffer(rawStream_, (*rawBuffers)[i].get()) < 0)) {
                setError(error, "Failed to attach buffers to a libcamera request.");
                return false;
            }

            requests_.push_back(std::move(request));
        }

        return true;
    }

    // The VMAX quantum in lines (design §7.3): IMX585 2 (MEASURED, T56: 14.8 µs steps at HMAX 550); every other
    // family 1 (UNCONFIRMED; the IMX283's comes from its driver map later).
    int phaseLockVmaxStep() const
    {
        return sensorFamily_ == SensorFamily::Imx585 ? 2 : 1;
    }

    // The period in ns that a FrameDurationLimits {min, max} pin gives (controlsMutex_, for H). min != max takes
    // libcamera's default blanking: whole lines of H, VMAX floored to the step. {d, d} lands on the helper's
    // (HMAX, VMAX) lattice next to d. Without H: whole microseconds.
    int64_t pinPeriodNs(int64_t minUs, int64_t maxUs) const
    {
        if (maxUs == minUs || !(phaseLockLineUs_ > 0.0))
            return minUs * 1000;
        const int64_t step = phaseLockVmaxStep();
        const int64_t lines = static_cast<int64_t>(std::floor(static_cast<double>(minUs) / phaseLockLineUs_)) / step * step;
        return std::llround(static_cast<double>(lines) * phaseLockLineUs_ * 1000.0);
    }

    // controlsMutex_: no stretch waits for a request, and none is awaited. Called when FramePhaseLock's hold has
    // ended, and when a stretch never runs (its request could not carry it or failed to queue, the stream stopped):
    // then nothing holds the PI or a take's gate for it, and no "not seen" follows.
    void forgetPhaseLockStretch()
    {
        phaseLockStretchPendingUs_ = 0;
        phaseLockStretchSentUs_ = 0;
        phaseLockStretchNs_ = 0;
        phaseLockStretchEchoed_ = false;
        phaseLock_.cancelStretch();
    }

    // APERTAR_PHASE_LOCK_LOG for the trace, read at most once per second of sensor time, not per frame
    // (controlsMutex_).
    bool phaseLockTraceOn(int64_t timestampNs)
    {
        if (phaseLockTraceReadNs_ < 0 || timestampNs < phaseLockTraceReadNs_ ||
            timestampNs - phaseLockTraceReadNs_ >= 1000000000) {
            phaseLockTraceReadNs_ = timestampNs;
            phaseLockTraceOn_ = boolEnvValue("APERTAR_PHASE_LOCK_LOG", false);
        }
        return phaseLockTraceOn_;
    }

    // One trace line per frame (design §7.4, §10 Part 1): the grid slot and error, the lines the frame ran (v, 0
    // without H or a FrameDuration, or with the lock off), the lock state, and on the frame they come from the arm,
    // the pin pushed and the stretch requested for the next request, "echo" on the frame that echoes the stretch's
    // pin and "landed" on the stretched frame. Integers only, built in one string (controlsMutex_), which the caller
    // writes with one call.
    std::string phaseLockTraceLine(const FramePhaseLock::Decision &decision, int64_t timestampNs, int64_t lines,
                                   bool echo)
    {
        std::string line;
        line.reserve(256);
        char number[24];
        const auto put = [&](const char *key, int64_t value) {
            line += key;
            const int length = std::snprintf(number, sizeof(number), "%lld", static_cast<long long>(value));
            if (length > 0)
                line.append(number, static_cast<size_t>(length));
        };
        line += "ApertarCore phase-lock trace:";
        put(" slot=", decision.slot);
        put(" ts=", timestampNs);
        put(" err_ns=", decision.errorNs);
        put(" v=", lines);
        put(" lock=", decision.active ? 1 : 0);
        put(" locked=", decision.locked ? 1 : 0);
        if (decision.rearmed) {
            line += " arm=";
            line += phaseLockArmReasonName(decision.armReason);
        }
        if (decision.pushDuration)
            put(" push=", decision.durationUs);
        if (decision.stretch)
            put(" stretch=", decision.stretchUs);
        if (echo)
            line += " echo";
        if (decision.stretchLanded)
            line += " landed";
        line += '\n';
        return line;
    }

    // Frame-rate phase lock on one absolute grid (design §7.2-§7.4): one step per completed
    // frame, referenced to CLOCK_BOOTTIME (the SensorTimestamp domain, which is also where the
    // audio samples are stamped, so no audio change is needed). Runs on the completion thread.
    // Returns true while a stretch is in flight, lock on or off: the take's first-frame gate waits it out. With
    // APERTAR_PHASE_LOCK_LOG on, `trace` gets the frame's trace line, for the caller to write outside controlsMutex_.
    bool stepFramePhaseLock(libcamera::Request *request, std::string &trace)
    {
        const auto timestamp = request->metadata().get(libcamera::controls::SensorTimestamp);
        bool recording = false;
        bool releasedForRamp = false;
        {
            std::lock_guard lock(recordingFrameMutex_);
            // A decided take counts from its start, not from its gate: no stretch may land in it (§6.2 step 5).
            recording = takePending_ || recordingFramesEnabled_;
            releasedForRamp = phaseLockReleasedForRamp_;
        }
        // A still capture owns the request controls (requeueRequest), so no stretch is decided meanwhile.
        bool photoBusy = false;
        {
            std::lock_guard lock(photoCaptureMutex_);
            photoBusy = !pendingPhotoCaptures_.empty() || stillExposureActive_ || restoreStillPreviewControls_;
        }
        // settings_ is read here under the shared session-settings lock the
        // completion callback holds; controlsMutex_ guards the lock state itself.
        std::lock_guard<std::mutex> lock(controlsMutex_);
        // This request has left the queue; its pin still decides the frames up to kPhaseLockPinDelayFrames after
        // its own (the sensor's VBLANK delay, fpsRampGraceFrames).
        int64_t completedNs = 0;
        if (const uint64_t cookie = request->cookie(); cookie < phaseLockRequestPeriodNs_.size()) {
            completedNs = phaseLockRequestPeriodNs_[cookie];
            phaseLockRequestPeriodNs_[cookie] = 0;
        }
        std::copy_backward(phaseLockCompletedNs_.begin(), phaseLockCompletedNs_.end() - 1, phaseLockCompletedNs_.end());
        phaseLockCompletedNs_[0] = completedNs;
        if (!timestamp)
            return phaseLock_.stretchAge >= 0;
        // After an FPS change the sensor runs the old period for a few frames; a servo
        // armed on the new nominal would bank that as phase error and sit on its clamp
        // for hundreds of frames. Stay released until the ramp grace has passed (T31), and for the rest of a
        // Speed Ramp take once it has changed its fps.
        const bool enabled = settings_.fpsPhaseLock && !settings_.photoModeEnabled && settings_.fps > 1.0 &&
            !releasedForRamp && !inFpsRampGrace(static_cast<int64_t>(*timestamp / 1000));
        const bool wasActive = phaseLock_.active;
        if (!wasActive) {
            // Gains tune on the Pi without a rebuild (Cinemate kept them as live keys
            // for the same reason): APERTAR_PHASE_LOCK_KP / _KI / _DEADBAND_US / _CLAMP_US.
            static const FramePhaseLock::Tuning tuning = [] {
                FramePhaseLock::Tuning t;
                auto env = [](const char *name, double fallback) {
                    const char *value = std::getenv(name);
                    if (!value || !*value) return fallback;
                    char *end = nullptr;
                    const double parsed = std::strtod(value, &end);
                    return (end && end != value && parsed > 0.0) ? parsed : fallback;
                };
                t.proportional = env("APERTAR_PHASE_LOCK_KP", t.proportional);
                t.integral = env("APERTAR_PHASE_LOCK_KI", t.integral);
                t.deadbandUs = env("APERTAR_PHASE_LOCK_DEADBAND_US", t.deadbandUs);
                t.clampUs = env("APERTAR_PHASE_LOCK_CLAMP_US", t.clampUs);
                return t;
            }();
            phaseLock_.tuning = tuning;
        }
        // The grid's period is the take's exact rational rate (25 -> 25000/1000, 23.976 -> 24000/1001).
        const auto [rateNum, rateDen] = recordingFrameRate(settings_.fps);
        const double periodNs = 1e9 * static_cast<double>(rateDen) / static_cast<double>(rateNum);
        const bool traceOn = phaseLockTraceOn(static_cast<int64_t>(*timestamp));
        // This frame's FrameDuration, for the in-flight sum, the stretched frame and the trace's v only.
        int64_t frameDurationUs = 0;
        if (enabled || phaseLockStretchSentUs_ > 0 || traceOn) {
            if (const auto frameDuration = request->metadata().get(libcamera::controls::FrameDuration);
                frameDuration && *frameDuration > 0)
                frameDurationUs = normalizeFrameDurationToUs(static_cast<int64_t>(*frameDuration), settings_.fps);
        }
        const bool prerollPinned = prerollPinUs_.load(std::memory_order_acquire) > 0;
        FramePhaseLock::Input in;
        in.enabled = enabled;
        in.recording = recording;
        // No stretch while this arm's saturated flag is latched (at a mode's top fps the frames cannot hold T, so
        // the phase would drift off again after every stretch), while a storage pre-roll pin owns every request, or
        // while a still capture does (its requests carry no stretch, which would be decided and cancelled every frame).
        in.stretchAllowed = !(phaseLockSaturated_ && wasActive) && !prerollPinned && !photoBusy;
        in.prerollPinned = prerollPinned;
        in.rateNum = rateNum;
        in.rateDen = rateDen;
        in.timestampNs = static_cast<int64_t>(*timestamp);
        in.lineUs = phaseLockLineUs_;
        in.vmaxStep = phaseLockVmaxStep();
        if (enabled) {
            // Everything already decided between this frame's start and the frame a stretch sent now
            // would lengthen (design §7.4): this frame's own FrameDuration, the kPhaseLockPinDelayFrames
            // requests completed last, and the requests still queued. With fewer, the stretch misses the slot
            // by what it leaves out (at 24 fps about 7.4 µs per base pin).
            double excessNs = frameDurationUs > 0 ? static_cast<double>(frameDurationUs) * 1000.0 - periodNs : 0.0;
            for (const int64_t ns : phaseLockCompletedNs_)
                if (ns > 0) excessNs += static_cast<double>(ns) - periodNs;
            for (const int64_t ns : phaseLockRequestPeriodNs_)
                if (ns > 0) excessNs += static_cast<double>(ns) - periodNs;
            in.inFlightExcessNs = std::llround(excessNs);
        }
        // The stretch in flight, lock on or off: the echo of its pin (the IPA reports the limits it validated for
        // the request) shows it went out; from that frame on, the stretched frame is the first whose FrameDuration
        // is the stretch's own period, kPhaseLockPinDelayFrames later on this sensor.
        bool echo = false;
        if (phaseLockStretchSentUs_ > 0) {
            if (!phaseLockStretchEchoed_) {
                const auto echoedLimits = request->metadata().get(libcamera::controls::FrameDurationLimits);
                echo = echoedLimits && echoedLimits->size() == 2 && (*echoedLimits)[0] == phaseLockStretchSentUs_;
                phaseLockStretchEchoed_ = echo;
            }
            in.stretchLanded = phaseLockStretchEchoed_ && frameDurationUs > 0 &&
                std::llabs(frameDurationUs * 1000 - phaseLockStretchNs_) <=
                    FramePhaseLock::landingToleranceNs(phaseLockLineUs_);
        }
        in.requestCount = static_cast<int>(requests_.size());
        const FramePhaseLock::Decision decision = phaseLock_.step(in);
        // The grid error of every frame, lock on or off (fps_phase_lock_err_us).
        lastPhaseErrorUs_ = decision.phaseErrorUs;
        // Before the early return below, so the trace also runs with the lock off (test 1.2). v only with the
        // lock's {d, d+1} pins, which keep the line at HBLANK's minimum (fix A); a {d, d} pin re-chooses it.
        if (traceOn)
            trace = phaseLockTraceLine(decision, in.timestampNs,
                vblankOnlyPins_ && frameDurationUs > 0 && phaseLockLineUs_ > 0.0
                    ? std::llround(static_cast<double>(frameDurationUs) / phaseLockLineUs_) : 0, echo);
        if (decision.stretchNotSeen && phaseLockStretchSentUs_ > 0)
            std::cerr << "ApertarCore phase-lock: stretch not seen stretch_us=" << phaseLockStretchSentUs_
                      << " echo=" << (phaseLockStretchEchoed_ ? 1 : 0) << "\n";
        if (decision.stretchesStopped)
            std::cerr << "ApertarCore phase-lock: stretches stopped after " << FramePhaseLock::kStopStretchesAfterNotSeen
                      << " not seen in a row, the PI pulls in alone until the next arm\n";
        if (!decision.holding)
            forgetPhaseLockStretch();
        if (!decision.active) {
            if (wasActive)
                std::cerr << "ApertarCore phase-lock: released\n";
            phaseLockDurationUs_.reset();
            phaseLockSaturated_ = false;
            return decision.holding;
        }
        if (decision.rearmed) {
            // No return: the arm frame is a full frame, and its push and stretch go out below.
            phaseLockDurationUs_.reset();
            phaseLockSaturated_ = false;
            // Requests already in flight carry Core's own pin (controlsForSettings: the truncated nominal period)
            // or the last arm's; their echoes are not saturation. The ring keeps what it has.
            recentPhaseLockPins_[recentPhaseLockPinIndex_++ % recentPhaseLockPins_.size()] =
                static_cast<int64_t>(1000000.0 / settings_.fps);
            std::cerr << "ApertarCore phase-lock: armed fps=" << settings_.fps
                      << " nominal_us=" << phaseLock_.nominalUs << " ref=boottime"
                      << " kp=" << phaseLock_.tuning.proportional << " ki=" << phaseLock_.tuning.integral
                      << " deadband_us=" << phaseLock_.tuning.deadbandUs << " clamp_us=" << phaseLock_.tuning.clampUs
                      << " reason=" << phaseLockArmReasonName(decision.armReason) << "\n";
        }
        if (decision.takePhaseKept)
            std::cerr << "ApertarCore phase-lock: the take keeps its own phase err_us="
                      << std::lround(decision.phaseErrorUs) << " (not synced)\n";
        if (decision.servoRan) {
            // Saturation: the IPA echoes the validated FrameDurationLimits in the
            // metadata. A pinned {d,d+1} (or Core's own {d,d}) whose lower end comes
            // back as something we never pinned was clamped to the mode's limits; at
            // a mode's top fps the servo can then only lengthen frames and the clamp
            // would hide it (one line per arm).
            if (const auto echoed = request->metadata().get(libcamera::controls::FrameDurationLimits);
                echoed && echoed->size() == 2 && (*echoed)[1] - (*echoed)[0] <= 1 && !phaseLockSaturated_) {
                const int64_t echoedUs = (*echoed)[0];
                bool pinned = false;
                for (const int64_t pin : recentPhaseLockPins_)
                    pinned = pinned || (pin != 0 && pin == echoedUs);
                if (!pinned) {
                    phaseLockSaturated_ = true;
                    std::cerr << "ApertarCore phase-lock: saturated echoed_us=" << echoedUs
                              << " requested_us=" << decision.durationUs << " nominal_us=" << phaseLock_.nominalUs << "\n";
                }
            }
        }
        if (decision.pushDuration)
            phaseLockDurationUs_ = decision.durationUs;
        // The stretch rides the next request only (requeueRequest); the lock pin follows it.
        // A stretch decided on the frame the previous hold ends keeps nothing of the old one: its echo and its
        // sent pin are cleared before it goes out.
        if (decision.stretch) {
            phaseLockStretchPendingUs_ = decision.stretchUs;
            phaseLockStretchSentUs_ = 0;
            phaseLockStretchNs_ = decision.stretchNs;
            phaseLockStretchEchoed_ = false;
        }
        if (decision.servoRan && (phaseLock_.frames % 250) == 0 && boolEnvValue("APERTAR_PHASE_LOCK_LOG", false))
            std::cerr << "ApertarCore phase-lock: frames=" << phaseLock_.frames
                      << " err_us=" << std::lround(decision.phaseErrorUs)
                      << " dur_us=" << decision.durationUs
                      << " pushes=" << phaseLock_.pushes << "\n";
        return decision.holding;
    }

    void requeueRequest(libcamera::Request *request)
    {
        if (!request)
            return;

        request->reuse(libcamera::Request::ReuseBuffers);
        {
            std::lock_guard<std::mutex> lock(controlsMutex_);
            if (!pendingControls_.empty()) {
                request->controls().merge(pendingControls_);
                pendingControls_.clear();
            }
        }

        bool exposureArmed = false;
        {
            std::lock_guard lock(photoCaptureMutex_);
            auto applyBracketControls = [&](const PendingPhotoCapture &pending, bool expose) {
                auto lockedSettings = pending.settings;
                // Do not send ColourTemperature together with explicit gains:
                // calibrated Kelvin selection would replace the latched AWB gains.
                lockedSettings.whiteBalanceAvailable = false;
                request->controls().merge(controlsForSettings(lockedSettings, sensorFamily_, camera_->controls(),
                    {configuredSensorWidth_, configuredSensorHeight_}, camera_->properties(), monochromeSensor_, expose),
                    libcamera::ControlList::MergePolicy::OverwriteExisting);
                request->controls().set(libcamera::controls::AnalogueGain, pending.lockedGain);
                if (!monochromeSensor_ && pending.lockedWb.valid() && pending.settings.whiteBalanceAvailable) {
                    request->controls().set(libcamera::controls::AwbEnable, false);
                    const std::array<float, 2> gains{pending.lockedWb.red, pending.lockedWb.blue};
                    request->controls().set(libcamera::controls::ColourGains, libcamera::Span<const float, 2>(gains));
                }
            };
            if (restoreStillPreviewControls_) {
                if (!pendingPhotoCaptures_.empty() && pendingPhotoCaptures_.front().bracket)
                    applyBracketControls(pendingPhotoCaptures_.front(), false);
                else
                    request->controls().merge(controlsForSettings(settings_, sensorFamily_, camera_->controls(),
                        {configuredSensorWidth_, configuredSensorHeight_}, camera_->properties(), monochromeSensor_),
                        libcamera::ControlList::MergePolicy::OverwriteExisting);
                restoreStillPreviewControls_ = false;
            } else if (!pendingPhotoCaptures_.empty()) {
                auto &pending = pendingPhotoCaptures_.front();
                if (pending.bracket && !pending.locksApplied) {
                    // ISP WB and sensor gain have different control delays. Settle
                    // both before scheduling the one-request shutter pulse.
                    applyBracketControls(pending, false);
                    pending.locksApplied = true;
                    pending.queuedAt = std::chrono::steady_clock::now();
                } else if ((pending.bracket || needsLongStillExposure(pending.settings)) && !pending.exposureArmed &&
                           (!pending.bracket || pending.locksReady)) {
                    // Apply the slow shutter to one request only. The following request
                    // restores preview timing before another long frame can be scheduled.
                    if (pending.bracket) {
                        applyBracketControls(pending, true);
                        timespec now{};
                        if (::clock_gettime(CLOCK_BOOTTIME, &now) == 0)
                            pending.earliestSensorTimestampNs = int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
                    } else
                        request->controls().merge(controlsForSettings(pending.settings, sensorFamily_, camera_->controls(),
                            {configuredSensorWidth_, configuredSensorHeight_}, camera_->properties(), monochromeSensor_, true),
                            libcamera::ControlList::MergePolicy::OverwriteExisting);
                    pending.exposureArmed = true;
                    pending.queuedAt = std::chrono::steady_clock::now();
                    stillExposureDeadline_ = pending.queuedAt + std::chrono::microseconds(pending.settings.shutterUs);
                    restoreStillPreviewControls_ = true;
                    exposureArmed = true;
                }
            }
        }
        if (exposureArmed) emitStillExposureEvent();

        // Phase lock: pin this request's frame duration. Set after every merge above,
        // so it wins; skipped while a still capture owns the exposure.
        bool carriesStretch = false;
        int64_t sentPeriodBeforeNs = 0;
        {
            bool photoBusy = false;
            {
                std::lock_guard lock(photoCaptureMutex_);
                photoBusy = !pendingPhotoCaptures_.empty() || stillExposureActive_ || restoreStillPreviewControls_;
            }
            // No settings_ read here: requeueRequest also runs from the ProRes and
            // H.264 release paths without the session-settings lock. applyControls
            // clears the pin under controlsMutex_ when photo mode, fps or the switch
            // changes, so the pin's presence is the only condition needed.
            std::lock_guard<std::mutex> lock(controlsMutex_);
            int64_t stretchUs = 0;
            if (phaseLockDurationUs_ && !photoBusy) {
                // {d, d+1}, not {d, d}: the qbc libcamera's IMX585 helper re-chooses the
                // line length (HMAX) for every single-value pin, so 1 us pushes became
                // 5-8 % line-length jumps and one-frame exposure steps (flicker,
                // hardware-log 2026-10-26). A range takes libcamera's default blanking:
                // HMAX stays at the mode minimum and the frame rounds down to whole lines,
                // as on Cinemate's libcamera, so the servo dithers adjacent line counts.
                // A stretch (design §7.4) replaces the lock pin on this one request.
                stretchUs = phaseLockStretchPendingUs_;
                const int64_t pinUs = stretchUs > 0 ? stretchUs : *phaseLockDurationUs_;
                const int64_t range[2] = { pinUs, pinUs + 1 };
                request->controls().set(libcamera::controls::FrameDurationLimits,
                                        libcamera::Span<const int64_t, 2>(range));
            }
            // Storage pre-roll: the exact period on every request, so the take cannot fall back to an older limit.
            // {p, p+1} with the lock on (fix A), like the base pin; it overrides a lock or stretch pin.
            if (const int64_t prerollPin = prerollPinUs_.load(std::memory_order_acquire); prerollPin > 0 && !photoBusy) {
                const int64_t range[2] = { prerollPin, vblankOnlyPins_ ? prerollPin + 1 : prerollPin };
                request->controls().set(libcamera::controls::FrameDurationLimits,
                                        libcamera::Span<const int64_t, 2>(range));
                stretchUs = 0;
            }
            // A stretch sent now: the lock looks for its echo and its frame. One this request cannot carry (no lock
            // pin, a still capture, the pre-roll pin) never runs, so nothing waits for it.
            if (stretchUs > 0) {
                phaseLockStretchSentUs_ = stretchUs;
                phaseLockStretchPendingUs_ = 0;
            } else if (phaseLockStretchPendingUs_ > 0) {
                forgetPhaseLockStretch();
            }
            carriesStretch = stretchUs > 0;
            // The pin this request actually carries, from the merges above or from here: the saturation ring
            // takes it (so a pre-roll's p is no false "saturated"), and so does the period record the stretch
            // counts. A request without the control keeps the limits the IPA was given last.
            sentPeriodBeforeNs = phaseLockSentPeriodNs_;
            if (const auto limits = request->controls().get(libcamera::controls::FrameDurationLimits);
                limits && limits->size() == 2) {
                recentPhaseLockPins_[recentPhaseLockPinIndex_++ % recentPhaseLockPins_.size()] = (*limits)[0];
                phaseLockSentPeriodNs_ = pinPeriodNs((*limits)[0], (*limits)[1]);
            }
            if (const uint64_t cookie = request->cookie(); cookie < phaseLockRequestPeriodNs_.size())
                phaseLockRequestPeriodNs_[cookie] = phaseLockSentPeriodNs_;
        }

        if (running_.load() && camera_) {
            if (camera_->queueRequest(request) < 0) {
                ++requeueFailures_;
                if (requeueFailures_ == 1 || (requeueFailures_ % 30) == 0) {
                    std::cerr << "ApertarCore drop[requeue-failed]: total="
                              << requeueFailures_ << "\n";
                }
                // Not in flight after all, nor the stretch it carried, and the IPA never got its limits.
                std::lock_guard<std::mutex> lock(controlsMutex_);
                phaseLockSentPeriodNs_ = sentPeriodBeforeNs;
                if (const uint64_t cookie = request->cookie(); cookie < phaseLockRequestPeriodNs_.size())
                    phaseLockRequestPeriodNs_[cookie] = 0;
                if (carriesStretch)
                    forgetPhaseLockStretch();
            }
        }
    }

    void requestComplete(libcamera::Request *request)
    {
        if (!request || request->status() == libcamera::Request::RequestCancelled)
            return;

        if (!running_.load())
            return;

        // Capture callbacks read strings and settings while button/API controls
        // can replace them. Keep the settings -> controls lock order consistent.
        std::shared_lock settingsLock(sessionSettingsMutex_);
        noteFrameForPreroll(request);
        if (!capturePriorityAdjusted_) {
            capturePriorityAdjusted_ = true;
            // Only this callback thread changes priority, not encoder workers.
            const int tid = static_cast<int>(::syscall(SYS_gettid));
            // APERTAR_RT_CAPTURE_PRIORITY=1..99: SCHED_FIFO for this thread alone (needs LimitRTPRIO on the
            // unit). The capture callback then preempts every SCHED_OTHER thread of Core (writers, copy worker,
            // WebUI) instead of competing with them under CFS; the writers keep their priorities, unlike the
            // whole-process chrt of APERTAR_RT=1 (kb working/dng-chain, V/H15). Off by default.
            const unsigned int rtPriority = unsignedEnvValue("APERTAR_RT_CAPTURE_PRIORITY", 0, 0, 99);
            bool realtime = false;
            if (rtPriority > 0) {
                sched_param param{};
                param.sched_priority = static_cast<int>(rtPriority);
                if (::sched_setscheduler(tid, SCHED_FIFO, &param) == 0) {
                    realtime = true;
                    std::cerr << "ApertarCore capture scheduling: thread=" << tid << " SCHED_FIFO priority=" << rtPriority << "\n";
                } else {
                    std::cerr << "ApertarCore capture scheduling: SCHED_FIFO refused (" << std::strerror(errno)
                              << "); is LimitRTPRIO set on the unit? falling back to nice\n";
                }
            }
            // LimitNICE=-5 permits this bounded boost without CAP_SYS_NICE.
            if (!realtime) {
                if (::setpriority(PRIO_PROCESS, static_cast<id_t>(tid), -5) == 0)
                    std::cerr << "ApertarCore capture scheduling: thread=" << tid << " nice=-5\n";
                else
                    std::cerr << "ApertarCore capture scheduling: normal priority retained ("
                              << std::strerror(errno) << ")\n";
            }
        }

        WhiteBalanceMeasurement whiteBalance;
        if (auto temperature = request->metadata().get(libcamera::controls::ColourTemperature);
            temperature && *temperature > 0)
            whiteBalance.kelvin = static_cast<uint32_t>(*temperature);
        if (auto gains = request->metadata().get(libcamera::controls::ColourGains);
            gains && gains->size() >= 2) {
            whiteBalance.red = (*gains)[0];
            whiteBalance.blue = (*gains)[1];
        }
        if (!whiteBalance.valid()) {
            whiteBalance.red = 0.0f;
            whiteBalance.blue = 0.0f;
        }
        if (monochromeSensor_) {
            whiteBalance.kelvin = 0;
            whiteBalance.red = whiteBalance.blue = 1.0f;
        }
        {
            std::lock_guard<std::mutex> lock(whiteBalanceMutex_);
            whiteBalanceMeasured_ = whiteBalance;
            measuredExposureUs_ = uint32_t(std::max(0, request->metadata().get(libcamera::controls::ExposureTime).value_or(0)));
            measuredAnalogueGain_ = request->metadata().get(libcamera::controls::AnalogueGain).value_or(0);
            measuredCcm_.reset();
            if (usesStillBracketing(settings_)) {
                if (auto matrix = request->metadata().get(libcamera::controls::ColourCorrectionMatrix);
                    matrix && matrix->size() >= 9 && std::all_of(matrix->begin(), matrix->end(), [](float x) { return std::isfinite(x); })) {
                    measuredCcm_.emplace();
                    std::copy_n(matrix->begin(), 9, measuredCcm_->begin());
                }
            }
        }

        std::string phaseLockTrace;
        const bool phaseLockHolding = stepFramePhaseLock(request, phaseLockTrace);
        if (!phaseLockTrace.empty())
            std::cerr << phaseLockTrace;
        capturePhotoFrame(request, whiteBalance);
        bool recoveredPreview = false;
        bool exposePreview = true;
        {
            std::lock_guard lock(photoCaptureMutex_);
            if (stillExposureActive_ && pendingPhotoCaptures_.empty() && !restoreStillPreviewControls_) {
                const auto exposure = request->metadata().get(libcamera::controls::ExposureTime);
                if (exposure && *exposure <= int32_t(stillPreviewExposureLimitUs + 1000)) {
                    stillExposureActive_ = false;
                    recoveredPreview = true;
                }
            }
            exposePreview = !stillExposureActive_;
        }
        if (exposePreview) publishPreviewFrame(request);
        if (recoveredPreview) emitStillExposureEvent();
        {
            std::lock_guard lock(recordingFrameMutex_);
            if (recordingFramesEnabled_) {
                bool ready = true;
                const auto gateTimestamp = request->metadata().get(libcamera::controls::SensorTimestamp);
                const int64_t gateTsUs = gateTimestamp ? static_cast<int64_t>(*gateTimestamp / 1000) : 0;
                // The stop gate (design 6.2): a frame at or after stop_us is requeued, not recorded, and wakes the
                // stopper that waits for it.
                if (recordingStopBootUs_ > 0 && gateTsUs > 0 && gateTsUs >= recordingStopBootUs_) {
                    ready = false;
                    stopGateSeen_ = true;
                    stopGateCv_.notify_all();
                }
                if (ready && waitingForRecordingCadence_) {
                    const auto timestamp = request->metadata().get(libcamera::controls::SensorTimestamp);
                    const auto duration = request->metadata().get(libcamera::controls::FrameDuration);
                    const int64_t expected = int64_t(std::llround(1000000 / settings_.fps));
                    ready = (!timestamp || *timestamp / 1000 >= recordingStartBootUs_) &&
                        (!duration || std::abs(normalizeFrameDurationToUs(*duration, settings_.fps) - expected) <= std::max<int64_t>(500, expected / 50));
                    // A stretch the lock sent before the take was decided must not land in it: wait until the
                    // stretched frame has run plus 2 frames, lock on or off (design §6.2 step 5), at most N + 6
                    // frames. A stretch that never went out holds nothing.
                    ready = ready && !phaseLockHolding;
                    if (ready) waitingForRecordingCadence_ = false;
                }
                // Test only (APERTAR_TEST_DROP_FRAME=n): the take's n-th frame is discarded before the record path.
                if (ready && testDropFrame_ > 0 && ++takeGateFrames_ == testDropFrame_) {
                    std::cerr << "ApertarCore test: dropped frame " << takeGateFrames_ << " of the take (ts_us=" << gateTsUs << ")\n";
                    ready = false;
                }
                if (ready) {
                    if (recordProcessedPreviewFrame(request) || recordRawFrame(request, whiteBalance)) {
                        noteFirstFrame(gateTsUs);   // the processed formats; raw has set it at its index anchor
                        if (gateTsUs > 0)
                            lastRecordedTsUs_.store(gateTsUs, std::memory_order_release);
                        return;
                    }
                }
            }
        }
        requeueRequest(request);
    }

    struct MappedPlane {
        void *mapping = nullptr;
        size_t mappingLength = 0;
        uint8_t *data = nullptr;
        size_t length = 0;
    };

    struct MappedPreviewBuffer {
        void *mapping = nullptr;
        size_t mappingLength = 0;
        uint8_t *data = nullptr;
    };

    struct PendingPhotoCapture {
        std::function<void()> onSaved;
        bool notifyCapture = false;
        bool exposureArmed = false;
        bool bracket = false;
        bool locksApplied = false;
        bool locksReady = false;
        float lockedGain = 0;
        WhiteBalanceMeasurement lockedWb;
        std::optional<std::array<float, 9>> lockedCcm;
        std::string basePath;
        CaptureSettings settings{};
        PhotoCaptureFormat format = PhotoCaptureFormat::Dng;
        std::chrono::steady_clock::time_point queuedAt = std::chrono::steady_clock::now();
        int64_t earliestSensorTimestampNs = [] {
            timespec now{};
            return ::clock_gettime(CLOCK_BOOTTIME, &now) == 0
                ? int64_t(now.tv_sec) * 1'000'000'000 + now.tv_nsec : int64_t(0);
        }();
    };

    struct CachedRawStreamInfo {
        bool valid = false;
        bool supported = false;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t stride = 0;
        uint32_t activeTopRows = 0;
        size_t activeLeftBytes = 0;
        size_t frameSize = 0;
        RawBitDepth bitDepth = RawBitDepth::Bits16;
        RawBitDepth transportBitDepth = RawBitDepth::Bits16;
        uint8_t unpackedBytesPerSample = 0;
        PixelPacking packing = PixelPacking::Unpacked;
        BayerPattern pattern = BayerPattern::RGGB;
        std::string formatName;
    };

    static bool mapPlane(const libcamera::FrameBuffer::Plane &plane, MappedPlane *mapped, std::string *error)
    {
        const uint32_t planeOffset = plane.offset == libcamera::FrameBuffer::Plane::kInvalidOffset
            ? 0
            : plane.offset;
        const long pageSize = std::max<long>(1, ::sysconf(_SC_PAGESIZE));
        const uint32_t pageMask = static_cast<uint32_t>(pageSize - 1);
        const off_t alignedOffset = static_cast<off_t>(planeOffset & ~pageMask);
        const size_t offsetDelta = static_cast<size_t>(planeOffset - static_cast<uint32_t>(alignedOffset));
        const size_t mapLength = offsetDelta + plane.length;

        void *mapping = ::mmap(nullptr, mapLength, PROT_READ, MAP_SHARED, plane.fd.get(), alignedOffset);
        if (mapping == MAP_FAILED) {
            setError(error, std::string("Failed to mmap raw buffer: ") + std::strerror(errno));
            return false;
        }

        mapped->mapping = mapping;
        mapped->mappingLength = mapLength;
        mapped->data = static_cast<uint8_t *>(mapping) + offsetDelta;
        mapped->length = plane.length;
        return true;
    }

    bool mapRawBuffers(std::string *error)
    {
        unmapRawBuffers();
        const auto &rawBuffers = this->rawBuffers();
        for (const auto &buffer : rawBuffers) {
            if (!buffer || buffer->planes().empty()) {
                setError(error, "Raw stream returned an empty frame buffer.");
                return false;
            }

            MappedPlane mapped;
            if (!mapPlane(buffer->planes().front(), &mapped, error)) {
                unmapRawBuffers();
                return false;
            }

            mappedRawBuffers_.emplace(buffer.get(), mapped);
        }

        return true;
    }

    bool mapPreviewBuffers(std::string *error)
    {
        unmapPreviewBuffers();
        libcamera::Stream *stream = h264Stream_ ? h264Stream_ : previewStream_;
        if (!allocator_ || !stream)
            return false;

        const auto &previewBuffers = processedBuffers(stream);
        for (const auto &buffer : previewBuffers) {
            if (!buffer || buffer->planes().empty()) {
                setError(error, "Preview stream returned an empty frame buffer.");
                unmapPreviewBuffers();
                return false;
            }

            const auto &planes = buffer->planes();
            const int fd = planes.front().fd.get();
            if (fd < 0) {
                setError(error, "Preview buffer has no valid DMABUF fd.");
                unmapPreviewBuffers();
                return false;
            }

            size_t mappingLength = 0;
            for (const auto &plane : planes) {
                if (plane.fd.get() != fd) {
                    setError(error, "Processed video recording does not support separate plane fds yet.");
                    unmapPreviewBuffers();
                    return false;
                }
                const size_t offset = plane.offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                    ? 0
                    : static_cast<size_t>(plane.offset);
                mappingLength = std::max(mappingLength, offset + static_cast<size_t>(plane.length));
            }

            if (mappingLength == 0) {
                setError(error, "Preview buffer mapping length is zero.");
                unmapPreviewBuffers();
                return false;
            }

            void *mapping = ::mmap(nullptr, mappingLength, PROT_READ, MAP_SHARED, fd, 0);
            if (mapping == MAP_FAILED) {
                setError(error, std::string("Failed to mmap preview buffer: ") + std::strerror(errno));
                unmapPreviewBuffers();
                return false;
            }

            MappedPreviewBuffer mapped;
            mapped.mapping = mapping;
            mapped.mappingLength = mappingLength;
            mapped.data = static_cast<uint8_t *>(mapping);
            mappedPreviewBuffers_.emplace(buffer.get(), mapped);
        }

        return !mappedPreviewBuffers_.empty();
    }

    void unmapPreviewBuffers()
    {
        for (auto &[buffer, mapped] : mappedPreviewBuffers_) {
            (void)buffer;
            if (mapped.mapping && mapped.mapping != MAP_FAILED)
                ::munmap(mapped.mapping, mapped.mappingLength);
        }
        mappedPreviewBuffers_.clear();
    }

    void unmapRawBuffers()
    {
        for (auto &[buffer, mapped] : mappedRawBuffers_) {
            (void)buffer;
            if (mapped.mapping && mapped.mapping != MAP_FAILED)
                ::munmap(mapped.mapping, mapped.mappingLength);
        }
        mappedRawBuffers_.clear();
    }

    uint64_t wallClockForSensorTimestamp(int64_t sensorTimestampUs)
    {
        return recordingClock_.wallTime(sensorTimestampUs > 0
            ? sensorTimestampUs : clockMicroseconds(CLOCK_BOOTTIME));
    }

    bool recordRawFrame(libcamera::Request *request, const WhiteBalanceMeasurement &whiteBalance)
    {
        if (!recorder_.active() || !rawStream_)
            return false;
        if (!whiteBalance.valid()) {
            if (!warnedMissingWhiteBalance_) {
                std::cerr << "ApertarCore RAW frame missing measured white balance; not writing guessed metadata.\n";
                warnedMissingWhiteBalance_ = true;
            }
            return false;
        }

        const CachedRawStreamInfo &rawInfo = rawStreamInfo_;
        if (!rawInfo.valid)
            return false;
        if (!rawInfo.supported) {
            if (!warnedUnsupportedRaw_) {
                warnedUnsupportedRaw_ = true;
                std::cerr << "ApertarCore recording skipped: unsupported raw format "
                          << rawInfo.formatName
                          << ". Expected a supported Bayer or monochrome RAW format.\n";
            }
            return false;
        }

        libcamera::FrameBuffer *buffer = request->findBuffer(rawStream_);
        if (!buffer)
            return false;

        auto mappedIt = mappedRawBuffers_.find(buffer);
        if (mappedIt == mappedRawBuffers_.end())
            return false;

        const MappedPlane &mapped = mappedIt->second;
        const size_t bytesUsed = !buffer->metadata().planes().empty()
            ? buffer->metadata().planes().front().bytesused
            : 0;
        const size_t activeFrameSize = activeRawFrameBytes(rawInfo.stride, rawInfo.height);
        const size_t candidateRawSize = std::min(mapped.length, bytesUsed > 0 ? bytesUsed : rawInfo.frameSize);
        const size_t activeOffsetBytes = static_cast<size_t>(rawInfo.stride) *
                                         static_cast<size_t>(rawInfo.activeTopRows) + rawInfo.activeLeftBytes;
        if (activeOffsetBytes >= candidateRawSize)
            return false;
        const size_t rawSize = activeFrameSize > 0
            ? std::min(candidateRawSize - activeOffsetBytes, activeFrameSize)
            : candidateRawSize - activeOffsetBytes;
        if (rawSize == 0 || rawSize > mapped.length)
            return false;

        int64_t timestampUs = 0;
        if (auto ts = request->metadata().get(libcamera::controls::SensorTimestamp))
            timestampUs = static_cast<int64_t>(*ts / 1000);
        else
            timestampUs = static_cast<int64_t>(buffer->metadata().timestamp / 1000);

        int64_t frameDurationUs = 0;
        if (auto frameDuration = request->metadata().get(libcamera::controls::FrameDuration);
            frameDuration && *frameDuration > 0) {
            frameDurationUs = normalizeFrameDurationToUs(static_cast<int64_t>(*frameDuration), settings_.fps);
        }

        trackRecordingCadence(timestampUs, frameDurationUs);

        // Speed ramping (T31): with the take's FPS free to move, the elapsed-time index
        // at the start rate would run ahead (ramp down) or fall behind (ramp up), so
        // frames are numbered by count and the clip keeps its start rate as the
        // timeline rate; fps-ramp.txt in the clip folder carries the capture rates.
        // A take with start_us keeps the time index (a hole where a frame was lost, the same index in both clips) until
        // its first Speed Ramp step, and counts after it; that frame is where the take turns unsynced (design 6.2).
        bool countOnly = settings_.fpsSpeedRamp;
        bool numberingSwitched = false;
        if (countOnly && takeSlotted_ && !rampCountNumbering_) {
            if (rampStepSeen()) {
                rampCountNumbering_ = true;
                numberingSwitched = true;
            } else {
                countOnly = false;
            }
        }
        const uint64_t frameIndex = recorder_.nextFrameIndex(timestampUs, countOnly);
        noteFirstFrame(timestampUs);   // nextFrameIndex has anchored the take on this frame if it is the first
        if (numberingSwitched) {
            rampSwitchFrame_ = static_cast<int64_t>(frameIndex);
            unsyncedFromTsUs_.store(timestampUs, std::memory_order_release);
            std::cerr << "ApertarCore take NOT SYNCED from frame " << frameIndex
                      << ": Speed Ramp step, numbering by count from here\n";
        }
        const uint64_t wallClockTimestampUs = wallClockForSensorTimestamp(timestampUs);
        CdngEncoder::Metadata metadata = metadataFromRequest(
            settings_,
            request->metadata(),
            frameIndex,
            timestampUs,
            wallClockTimestampUs,
            sensorFamily_,
            dngModel_, whiteBalance, rawInfo.pattern == BayerPattern::Monochrome);
        if (settings_.fpsSpeedRamp) {
            metadata.fps = stampFpsRampEvents(frameIndex);
            // FreeRun timecode counts frames at the clip rate from the first frame's
            // wall time, as a high-speed camera does; the frame's own wall time would
            // repeat or skip frame numbers through a ramped segment.
            if (frameIndex == 0 || rampFirstWallClockUs_ == 0)
                rampFirstWallClockUs_ = wallClockTimestampUs;
            metadata.timecodeWallClockUs = rampFirstWallClockUs_ + static_cast<uint64_t>(
                std::llround(static_cast<double>(frameIndex) * 1000000.0 / std::max(1.0, metadata.fps)));
            // The sensor switches period a few frames after the request: the first
            // frame whose own FrameDuration reaches the requested period is the real
            // transition for post.
            if (frameDurationUs > 0)
                pairFpsRampEvents(frameIndex, frameDurationUs, timestampUs);
        }

        // The completion callback is the only producer. If workers are already
        // behind, reject before handing over a frame that cannot be queued.
        if (!recorder_.hasCapacityForFrame(frameIndex))
            return false;

        DngRecordingQueue::PendingCopy copy;
        copy.request = request;
        copy.syncFd = cachedRawBuffers_.empty() ? -1 : buffer->planes().front().fd.get();
        copy.source = mapped.data + activeOffsetBytes;
        copy.size = rawSize;
        copy.mapCodes12 = clearHdrStoresCodes12(settings_) && rawInfo.packing == PixelPacking::Unpacked &&
            rawInfo.unpackedBytesPerSample == 2u && rawInfo.bitDepth == RawBitDepth::Bits12;
        copy.view.width = rawInfo.width;
        copy.view.height = rawInfo.height;
        copy.view.stride = rawInfo.stride;
        copy.view.bitDepth = rawInfo.bitDepth;
        copy.view.unpackedBytesPerSample = rawInfo.unpackedBytesPerSample;
        copy.view.sampleBits = settings_.rawBitDepth;
        copy.view.packing = rawInfo.packing;
        copy.view.bayerPattern = rawInfo.pattern;
        copy.view.timestampUs = timestampUs;
        copy.frameDurationUs = frameDurationUs;
        copy.metadata = std::move(metadata);

        if (!recorder_.enqueueCopy(std::move(copy)))
            return false;
        if (prerollMeasuring_.load(std::memory_order_acquire)) {
            // First and last enqueued frame of the pre-roll take: this callback is the only writer.
            if (prerollFrames_.load(std::memory_order_relaxed) == 0)
                prerollFirstUs_.store(timestampUs, std::memory_order_relaxed);
            prerollLastUs_.store(timestampUs, std::memory_order_relaxed);
            prerollFrames_.fetch_add(1, std::memory_order_release);
        }
        if (frameIndex == 0)
            gyroRecorder_.setVideoStartTimestampUs(static_cast<uint64_t>(std::max<int64_t>(0, timestampUs)), frameIndex);
        return true;
    }

    void capturePhotoFrame(libcamera::Request *request, const WhiteBalanceMeasurement &whiteBalance)
    {
        struct InFlightPhoto {
            std::atomic<unsigned> *counter = nullptr;
            CameraSession *session;
            ~InFlightPhoto() {
                if (counter) {
                    counter->fetch_sub(1, std::memory_order_release);
                    session->emitMediaWriteState();
                }
            }
        } inFlight{nullptr, this};
        PendingPhotoCapture pending;
        std::string captureError;
        {
            std::lock_guard<std::mutex> lock(photoCaptureMutex_);
            if (pendingPhotoCaptures_.empty())
                return;
            const auto &wanted = pendingPhotoCaptures_.front().settings;
            auto &front = pendingPhotoCaptures_.front();
            if (!front.bracket && needsLongStillExposure(wanted) && !front.exposureArmed)
                return;
            if (wanted.photoModeEnabled && wanted.longExposureEnabled && !wanted.shutterAuto) {
                const auto exposure = request->metadata().get(libcamera::controls::ExposureTime);
                const auto timestamp = request->metadata().get(libcamera::controls::SensorTimestamp);
                const bool preTriggerFrame = timestamp && *timestamp < pendingPhotoCaptures_.front().earliestSensorTimestampNs;
                // Do not save a preview exposure that started before the shutter press.
                const int64_t tolerance = front.bracket
                    ? std::max<int64_t>(std::max<uint32_t>(1, minimumStillExposureUs() * 3 / 4), wanted.shutterUs / 100)
                    : std::max<int64_t>(1000, wanted.shutterUs / 100);
                bool matching = !preTriggerFrame && exposure && std::abs(int64_t(*exposure) - wanted.shutterUs) <= tolerance;
                if (front.bracket) {
                    const auto gain = request->metadata().get(libcamera::controls::AnalogueGain);
                    bool locked = gain && std::abs(*gain - front.lockedGain) <= std::max(.001f, front.lockedGain * .005f);
                    if (!monochromeSensor_ && front.lockedWb.valid() && wanted.whiteBalanceAvailable)
                        locked &= whiteBalance.valid() && std::abs(whiteBalance.red - front.lockedWb.red) <= .005f &&
                                  std::abs(whiteBalance.blue - front.lockedWb.blue) <= .005f;
                    front.locksReady = front.locksApplied && locked;
                    matching &= front.exposureArmed && front.locksReady;
                }
                if (!matching) {
                    if (std::chrono::steady_clock::now() - pendingPhotoCaptures_.front().queuedAt >
                        std::chrono::microseconds(std::max<int64_t>(10'000'000, int64_t(wanted.shutterUs) * 3 + 5'000'000))) {
                        std::cerr << "ApertarCore still exposure timed out: requested_us=" << wanted.shutterUs
                                  << " actual_us=" << exposure.value_or(0)
                                  << " gain=" << request->metadata().get(libcamera::controls::AnalogueGain).value_or(0)
                                  << " locked_gain=" << front.lockedGain
                                  << " wb=" << whiteBalance.red << ',' << whiteBalance.blue
                                  << " locked_wb=" << front.lockedWb.red << ',' << front.lockedWb.blue << '\n';
                        captureError = "Still exposure or white balance did not settle; capture cancelled.";
                        stillCaptureError_ = captureError;
                        if (front.bracket) pendingPhotoCaptures_.clear();
                        else pendingPhotoCaptures_.pop_front();
                        restoreStillPreviewControls_ = true;
                        stillExposureActive_ = false;
                    }
                    if (captureError.empty()) return;
                }
            }
            if (captureError.empty()) {
                // Cover the descriptor -> RAW copy -> writer hand-off. A mode
                // change must not see an idle queue during that interval.
                photoFramesInFlight_.fetch_add(1, std::memory_order_release);
                inFlight.counter = &photoFramesInFlight_;
                pending = std::move(pendingPhotoCaptures_.front());
                pendingPhotoCaptures_.pop_front();
                if (pending.bracket && pendingPhotoCaptures_.empty())
                    restoreStillPreviewControls_ = true;
            }
        }
        if (!captureError.empty()) {
            if (exposureEvent_) exposureEvent_("{\"event\":\"photo_write_error\",\"photo_write_error\":\"" + apertar::escapeJson(captureError) + "\"}");
            emitStillExposureEvent();
            return;
        }

        const bool needsDng = photoFormatWritesDng(pending.format);
        const bool needsPreview = photoFormatWritesPreview(pending.format);
        const bool needsRaw = needsDng || needsPreview;

        std::vector<uint8_t> rawCopy;
        RawFrameView view;
        CdngEncoder::Metadata metadata;
        StillRenderSettings rendering;
        if (needsRaw) {
            if (!rawStream_)
                return;

            libcamera::FrameBuffer *buffer = request->findBuffer(rawStream_);
            if (!buffer)
                return;

            const auto mappedIt = mappedRawBuffers_.find(buffer);
            if (mappedIt == mappedRawBuffers_.end())
                return;

            const libcamera::StreamConfiguration &config = rawStream_->configuration();
            RawBitDepth bitDepth = RawBitDepth::Bits16;
            PixelPacking packing = PixelPacking::Unpacked;
            BayerPattern pattern = BayerPattern::RGGB;
            if (!formatToRawView(config.pixelFormat, &bitDepth, &packing, &pattern)) {
                std::cerr << "ApertarCore photo skipped: unsupported raw format "
                          << config.pixelFormat.toString() << "\n";
                return;
            }
            const CaptureSettings sanitizedPhotoSettings = sanitizeSettingsForSensor(pending.settings, sensorFamily_, monochromeSensor_);
            const RawBitDepth transportBitDepth = bitDepth;
            uint8_t unpackedBytesPerSample = packing == PixelPacking::Unpacked
                ? unpackedBytesPerSampleForTransport(transportBitDepth)
                : 0u;
            const RawBitDepth requestedStorageBitDepth = storageRawBitDepthForSettings(sanitizedPhotoSettings);
            if (packing == PixelPacking::PispCompressed1) {
                bitDepth = requestedStorageBitDepth;
            } else if (packing == PixelPacking::Unpacked &&
                       transportBitDepth == RawBitDepth::Bits16 &&
                       requestedStorageBitDepth != RawBitDepth::Bits16) {
                bitDepth = requestedStorageBitDepth;
                unpackedBytesPerSample = 2u;
            }

            const MappedPlane &mapped = mappedIt->second;
            const size_t bytesUsed = !buffer->metadata().planes().empty()
                ? buffer->metadata().planes().front().bytesused
                : 0;
            const uint32_t activeHeight = activeRawHeightForConfiguredStream(sensorFamily_,
                                                                             sanitizedPhotoSettings,
                                                                             config.size.width,
                                                                             config.size.height);
            const size_t activeFrameSize = activeRawFrameBytes(config.stride, activeHeight);
            const size_t candidateRawSize = std::min(mapped.length,
                                                     bytesUsed > 0 ? bytesUsed : static_cast<size_t>(config.frameSize));
            const uint32_t activeTopRows = activeRawTopRowsForConfiguredStream(sensorFamily_,
                                                                               sanitizedPhotoSettings,
                                                                               config.size.width,
                                                                               config.size.height);
            const size_t activeOffsetBytes = static_cast<size_t>(config.stride) *
                                             static_cast<size_t>(activeTopRows) + activeRawLeftBytes(
                activeRawLeftPixelsForConfiguredStream(sensorFamily_, sanitizedPhotoSettings,
                                                       config.size.width, config.size.height),
                packing, transportBitDepth, unpackedBytesPerSample);
            if (activeOffsetBytes >= candidateRawSize)
                return;
            const size_t rawSize = activeFrameSize > 0
                ? std::min(candidateRawSize - activeOffsetBytes, activeFrameSize)
                : candidateRawSize - activeOffsetBytes;
            if (rawSize == 0 || rawSize > mapped.length)
                return;

            rawCopy.resize(rawSize);
            if (!copyRawBytes(buffer, rawCopy.data(), mapped.data + activeOffsetBytes, rawSize)) {
                std::cerr << "ApertarCore photo skipped: RAW DMA synchronization failed\n";
                return;
            }

            int64_t timestampUs = 0;
            if (auto ts = request->metadata().get(libcamera::controls::SensorTimestamp))
                timestampUs = static_cast<int64_t>(*ts / 1000);
            else
                timestampUs = static_cast<int64_t>(buffer->metadata().timestamp / 1000);

            const uint64_t frameIndex = photoFrameCounter_.fetch_add(1, std::memory_order_relaxed);
            view.data = rawCopy.data();
            view.size = rawCopy.size();
            view.width = activeRawWidthForConfiguredStream(sensorFamily_, sanitizedPhotoSettings,
                                                           config.size.width, config.size.height);
            view.height = activeHeight;
            view.stride = config.stride;
            view.bitDepth = bitDepth;
            view.unpackedBytesPerSample = unpackedBytesPerSample;
            view.packing = packing;
            view.bayerPattern = pattern;
            view.timestampUs = timestampUs;

            metadata = metadataFromRequest(
                sanitizedPhotoSettings,
                request->metadata(),
                frameIndex,
                timestampUs,
                wallClockForSensorTimestamp(timestampUs),
                sensorFamily_,
                dngModel_, whiteBalance, pattern == BayerPattern::Monochrome);
            if (pending.bracket) {
                if (pending.settings.whiteBalanceAvailable) {
                    metadata.whiteBalanceKelvin = pending.settings.whiteBalanceKelvin;
                    if (pending.lockedWb.valid()) {
                        metadata.colourGains[0] = pending.lockedWb.red;
                        metadata.colourGains[1] = pending.lockedWb.blue;
                    }
                }
                if (pending.lockedCcm) {
                    metadata.hasColourMatrix = true;
                    std::copy_n(pending.lockedCcm->begin(), 9, metadata.colourMatrix);
                }
            }
            if (needsPreview) {
                // Use the actual ISP CCM, not a DNG calibration matrix or a later frame's WB.
                if (pending.bracket && pending.lockedCcm) {
                    rendering.ccm = *pending.lockedCcm;
                } else if (auto matrix = request->metadata().get(libcamera::controls::ColourCorrectionMatrix);
                    matrix && matrix->size() >= 9 &&
                    std::all_of(matrix->begin(), matrix->end(), [](float value) { return std::isfinite(value); })) {
                    std::copy_n(matrix->begin(), 9, rendering.ccm.begin());
                } else if (metadata.hasColourMatrix) {
                    std::copy_n(metadata.colourMatrix, 9, rendering.ccm.begin());
                }
                rendering.toneCurve = activeTuningGammaCurve();
            }
        }

        if (!photoWriter_.enqueue(std::move(rawCopy),
                                  view,
                                  std::move(metadata),
                                  pending.basePath,
                                  pending.format,
                                  std::move(rendering),
                                  std::move(pending.onSaved))) {
            std::cerr << "ApertarCore photo skipped: could not queue write for "
                      << pending.basePath << "\n";
        } else if (pending.notifyCapture && exposureEvent_) {
            exposureEvent_("{\"event\":\"photo_capture\"}");
        }
    }

    // ---- Speed ramping (T31) -------------------------------------------------
    // applyControls() reports every FPS change here. The grace window covers the
    // frames in which the sensor still runs the old period: the capture-gap
    // estimate and the phase lock sit out those frames instead of reading the
    // period change as drops or as phase error. During a take the change is also
    // queued for the ramp log; the next recorded frame stamps it with its index.
    //
    // A pending control rides the next requeued request, behind the N-1 already
    // queued (N = requests_.size(): 4 on ext4, 6 on exFAT/NTFS, 8-10 with Clear
    // HDR, T23/T29), then the sensor's two-frame VBLANK delay; so the new period
    // is programmed on frame ~N+2 after the request and first shows in a timestamp
    // delta on ~N+3 (DelayedControls writes at SOF, two frames ahead; a delta spans
    // the previous frame). Grace = N + 6 frames of the slower rate, at least 10;
    // APERTAR_FPS_RAMP_GRACE_FRAMES overrides it. The lag_frames= figure on the
    // frame= line is the measurement that sizes it on the Pi.
    double fpsRampGraceFrames() const
    {
        if (const char *value = std::getenv("APERTAR_FPS_RAMP_GRACE_FRAMES"); value && *value) {
            char *end = nullptr;
            const double parsed = std::strtod(value, &end);
            if (end && end != value && parsed >= 1.0 && parsed <= 200.0)
                return parsed;
        }
        return std::max(10.0, static_cast<double>(requests_.size()) + 6.0);
    }

    void noteFpsChange(double fromFps, double toFps, uint32_t shutterUs)
    {
        const double slowestFps = std::max(1.0, std::min(fromFps, toFps));
        const double graceFrames = fpsRampGraceFrames();
        std::lock_guard<std::mutex> lock(rampMutex_);
        // Never shorten a window a bigger, earlier jump still needs.
        rampGraceUntilUs_ = std::max(rampGraceUntilUs_, clockMicroseconds(CLOCK_BOOTTIME) +
            static_cast<int64_t>(graceFrames * 1000000.0 / slowestFps));
        FpsRampEvent event;
        event.bootUs = clockMicroseconds(CLOCK_BOOTTIME);
        event.fromFps = fromFps;
        event.toFps = toFps;
        event.shutterUs = shutterUs;
        rampEvents_.push_back(event);
        // Outside a take nothing stamps these, so keep only the newest few: a
        // dial swept in preview must not grow the list for the whole session.
        if (rampEventsStamped_ == 0 && rampEvents_.size() > 64)
            rampEvents_.erase(rampEvents_.begin(), rampEvents_.end() - 64);
    }

    bool inFpsRampGrace(int64_t sensorTimestampUs)
    {
        std::lock_guard<std::mutex> lock(rampMutex_);
        return sensorTimestampUs < rampGraceUntilUs_;
    }

    // Stamps queued changes with the index of this frame and returns the FPS the
    // take started with, which every frame's FrameRate tag and RecRun timecode use.
    double stampFpsRampEvents(uint64_t frameIndex)
    {
        std::lock_guard<std::mutex> lock(rampMutex_);
        for (; rampEventsStamped_ < rampEvents_.size(); ++rampEventsStamped_) {
            FpsRampEvent &event = rampEvents_[rampEventsStamped_];
            event.frameIndex = frameIndex;
            rampMinFps_ = std::min(rampMinFps_, event.toFps);
            rampMaxFps_ = std::max(rampMaxFps_, event.toFps);
        }
        return recordingBaseFps_ > 0.0 ? recordingBaseFps_ : settings_.fps;
    }

    // A change is applied when a frame's own FrameDuration has come within half
    // the step of the requested period: a 1 fps step at 100 fps (99 us) still
    // pairs, the phase lock's +/-1 us dither never does. Older changes whose
    // period the sensor skipped (stepper steps collapsed into one request) are
    // closed on the same frame and marked as not seen. One journal line per
    // transition, with the delta since the previous recorded frame and the lag in
    // frames since the request was stamped: that lag is what the grace must cover.
    void pairFpsRampEvents(uint64_t frameIndex, int64_t frameUs, int64_t timestampUs)
    {
        const int64_t deltaUs = rampLastTimestampUs_ > 0 ? timestampUs - rampLastTimestampUs_ : 0;
        rampLastTimestampUs_ = timestampUs;
        std::lock_guard<std::mutex> lock(rampMutex_);
        if (frameIndex == 0 || rampFirstSensorUs_ == 0)
            rampFirstSensorUs_ = timestampUs;
        rampFrameCount_ = std::max<uint64_t>(rampFrameCount_, frameIndex + 1);
        const size_t stamped = std::min(rampEventsStamped_, rampEvents_.size());
        for (size_t i = 0; i < stamped; ++i) {
            FpsRampEvent &event = rampEvents_[i];
            // DelayedControls needs at least two frames, so a frame closer to the
            // stamp than that still runs an older period.
            if (event.applied || frameIndex < event.frameIndex + 2)
                continue;
            const double targetUs = 1000000.0 / std::max(1.0, event.toFps);
            const double fromUs = 1000000.0 / std::max(1.0, event.fromFps);
            const double tolerance = std::max(8.0, std::fabs(targetUs - fromUs) * 0.5);
            if (std::fabs(static_cast<double>(frameUs) - targetUs) > tolerance)
                continue;
            unsigned superseded = 0;
            for (size_t j = 0; j <= i; ++j) {
                FpsRampEvent &older = rampEvents_[j];
                if (older.applied)
                    continue;
                older.applied = true;
                older.seen = (j == i);
                older.appliedFrameIndex = frameIndex;
                older.frameUs = frameUs;
                older.appliedOffsetUs = timestampUs - rampFirstSensorUs_;
                if (j != i) ++superseded;
            }
            std::cerr << "ApertarCore fps ramp: frame=" << frameIndex << " frame_us=" << frameUs
                      << " delta_us=" << deltaUs << " from=" << event.fromFps << " to=" << event.toFps
                      << " lag_frames=" << (frameIndex >= event.frameIndex ? frameIndex - event.frameIndex : 0)
                      << " superseded=" << superseded << "\n";
            break;
        }
    }

    // One line per FPS change in the clip folder, plus a stats line in the journal.
    // Nothing is written when the medium is gone (T28) or no change happened.
    void writeFpsRampLog(bool mediumGone)
    {
        std::vector<FpsRampEvent> events;
        double baseFps = 0.0, minFps = 0.0, maxFps = 0.0;
        uint64_t frames = 0;
        {
            std::lock_guard<std::mutex> lock(rampMutex_);
            const size_t stamped = std::min(rampEventsStamped_, rampEvents_.size());
            events.assign(rampEvents_.begin(), rampEvents_.begin() + static_cast<std::ptrdiff_t>(stamped));
            frames = rampFrameCount_;
            baseFps = recordingBaseFps_;
            minFps = rampMinFps_;
            maxFps = rampMaxFps_;
            rampEvents_.clear();
            rampEventsStamped_ = 0;
            recordingBaseFps_ = 0.0;
        }
        if (events.empty())
            return;
        std::cerr << "ApertarCore fps ramp stats: changes=" << events.size() << " base_fps=" << baseFps
                  << " min_fps=" << minFps << " max_fps=" << maxFps << "\n";
        if (mediumGone)
            return;
        const std::string folder = recorder_.folderPathString();
        if (folder.empty())
            return;
        const std::string path = folder + "/fps-ramp.txt";
        std::ofstream out(path, std::ios::trunc);
        if (!out) {
            std::cerr << "ApertarCore fps ramp: could not write " << path << "\n";
            return;
        }
        // tc_at_base: the applied frame's RecRun timecode at the clip rate, the
        // number an editor can scrub to on the conformed timeline.
        const int nominal = std::max(1, static_cast<int>(std::llround(baseFps)));
        auto timecodeAtBase = [nominal](uint64_t frame) {
            const uint64_t seconds = frame / static_cast<uint64_t>(nominal);
            char text[48]; // wide enough for four unsigned values, so -Wformat-truncation stays quiet
            std::snprintf(text, sizeof(text), "%02u:%02u:%02u:%02u",
                          static_cast<unsigned>((seconds / 3600) % 24), static_cast<unsigned>((seconds / 60) % 60),
                          static_cast<unsigned>(seconds % 60), static_cast<unsigned>(frame % static_cast<uint64_t>(nominal)));
            return std::string(text);
        };
        out << "# Apertar speed ramp log. Frames are numbered by count; the clip's timeline rate is base_fps.\n"
            << "# base_fps=" << baseFps << " min_fps=" << minFps << " max_fps=" << maxFps << "\n";
        if (rampSwitchFrame_ >= 0)
            out << "# numbering: by time (slot) up to frame " << rampSwitchFrame_ - 1 << ", by count from frame "
                << rampSwitchFrame_ << " (a take with start_us)\n";
        out << "# seen=0: the sensor skipped this period (superseded by a later request before it took effect)\n"
            << "# requested_frame applied_frame frame_us seen tc_at_base boot_us from_fps to_fps shutter_us applied_us\n";
        for (const FpsRampEvent &event : events) {
            out << event.frameIndex << ' ';
            if (event.applied)
                out << event.appliedFrameIndex << ' ' << event.frameUs << ' ' << (event.seen ? 1 : 0) << ' '
                    << timecodeAtBase(event.appliedFrameIndex);
            else
                out << "- - - -";
            out << ' ' << event.bootUs << ' ' << event.fromFps << ' ' << event.toFps << ' '
                << event.shutterUs << ' ';
            if (event.applied)
                out << event.appliedOffsetUs << '\n';
            else
                out << "-\n";
        }
        if (rampStretchAudio_ && baseFps > 0.0 && frames > 0) {
            PendingAudioStretch job;
            job.folder = folder;
            job.baseFps = baseFps;
            job.frames = frames;
            for (const FpsRampEvent &event : events) {
                if (event.applied && event.seen &&
                    (job.points.empty() || event.appliedFrameIndex > job.points.back().first))
                    job.points.emplace_back(event.appliedFrameIndex, event.appliedOffsetUs);
            }
            if (!job.points.empty())
                pendingAudioStretch_ = std::move(job);
        }
    }

    // Experimental (request 19): Rubber Band writes <clip>_stretched.wav, the clip's WAV
    // conformed to its timeline: each ramp segment slowed or sped by base_fps over its capture
    // rate, pitch kept. A key-frame map pins every applied change to its frame's place on the
    // timeline, so the stretch cannot drift (tempo commands in ffmpeg drift 20-50 ms per
    // change, measured 2026-10-28). Runs detached at low priority after the take; the
    // real-time WAV stays as it is. Needs the rubberband-cli package.
    void launchAudioStretch()
    {
        if (!pendingAudioStretch_)
            return;
        const PendingAudioStretch job = std::move(*pendingAudioStretch_);
        pendingAudioStretch_.reset();
        const std::filesystem::path folder(job.folder);
        const std::string clip = folder.filename().string();
        const std::filesystem::path wav = folder / (clip + ".wav");
        const uint32_t sampleRate = wavSampleRate(wav);
        if (sampleRate == 0) {
            std::cerr << "ApertarCore audio stretch (experimental): no readable WAV at " << wav << "\n";
            return;
        }
        const std::filesystem::path map = std::filesystem::temp_directory_path() / ("apertar-stretch-" + clip + ".map");
        {
            std::ofstream out(map, std::ios::trunc);
            if (!out) {
                std::cerr << "ApertarCore audio stretch (experimental): could not write " << map << "\n";
                return;
            }
            // No "0 0" line: Rubber Band anchors the start itself and reads a zero-length
            // first segment as a NaN ratio (it warns and ignores it).
            int64_t lastSource = 0, lastTarget = 0;
            for (const auto &[frame, offsetUs] : job.points) {
                const int64_t source = std::llround(static_cast<double>(offsetUs) * sampleRate / 1000000.0);
                const int64_t target = std::llround(static_cast<double>(frame) * sampleRate / job.baseFps);
                if (source <= lastSource || target <= lastTarget)
                    continue;
                out << source << ' ' << target << '\n';
                lastSource = source;
                lastTarget = target;
            }
        }
        const std::filesystem::path partial = folder / (clip + "_stretched.partial.wav");
        const std::filesystem::path stretched = folder / (clip + "_stretched.wav");
        std::ostringstream duration;
        duration << std::fixed << std::setprecision(6) << static_cast<double>(job.frames) / job.baseFps;
        const std::string command =
            "nice -n 15 rubberband --fine --quiet -D " + duration.str() + " --timemap " + shellQuote(map.string()) + ' ' +
            shellQuote(wav.string()) + ' ' + shellQuote(partial.string()) + " >/dev/null 2>&1"
            " && mv " + shellQuote(partial.string()) + ' ' + shellQuote(stretched.string()) +
            " && echo 'ApertarCore audio stretch (experimental): wrote '" + shellQuote(stretched.string()) + " >&2"
            " || { rm -f " + shellQuote(partial.string()) +
            "; echo 'ApertarCore audio stretch (experimental) failed for '" + shellQuote(wav.string()) +
            "'; is rubberband-cli installed?' >&2; }; rm -f " + shellQuote(map.string());
        std::cerr << "ApertarCore audio stretch (experimental): " << job.points.size() << " key frames, "
                  << job.frames << " frames at " << job.baseFps << " fps -> " << duration.str() << " s\n";
        // Detached: the grandchild belongs to init, so nothing has to wait for it.
        const pid_t child = ::fork();
        if (child == 0) {
            if (::fork() == 0) {
                ::setsid();
                const int nullFd = ::open("/dev/null", O_RDWR);
                if (nullFd >= 0) {
                    ::dup2(nullFd, STDIN_FILENO);
                    ::dup2(nullFd, STDOUT_FILENO);
                    ::close(nullFd);
                }
                ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char *>(nullptr));
                _exit(127);
            }
            _exit(0);
        }
        if (child > 0)
            while (::waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
            }
    }

    void trackRecordingCadence(int64_t timestampUs, int64_t frameDurationUs)
    {
        if (timestampUs <= 0)
            return;

        if (inFpsRampGrace(timestampUs)) {
            // The period is changing under us: a long or short delta here is the
            // ramp, not a drop. Keep the chain of timestamps intact and move on.
            haveLastRecordingSensorTimestamp_ = true;
            lastRecordingSensorTimestampUs_ = timestampUs;
            return;
        }

        if (!haveLastRecordingSensorTimestamp_) {
            haveLastRecordingSensorTimestamp_ = true;
            lastRecordingSensorTimestampUs_ = timestampUs;
            return;
        }

        if (timestampUs <= lastRecordingSensorTimestampUs_) {
            lastRecordingSensorTimestampUs_ = timestampUs;
            return;
        }

        const int64_t deltaUs = timestampUs - lastRecordingSensorTimestampUs_;
        lastRecordingSensorTimestampUs_ = timestampUs;

        int64_t nominalFrameUs = frameDurationUs;
        if (nominalFrameUs <= 0) {
            const double safeFps = std::max(1.0, settings_.fps);
            nominalFrameUs = static_cast<int64_t>(1000000.0 / safeFps);
        }
        if (nominalFrameUs <= 0)
            return;

        if (deltaUs > (nominalFrameUs * 3) / 2) {
            const int64_t estimate = (deltaUs + (nominalFrameUs / 2)) / nominalFrameUs - 1;
            if (estimate <= 0)
                return;

            const uint64_t droppedEstimate = static_cast<uint64_t>(estimate);
            recordingGapEstimate_ += droppedEstimate;
            dropWarning_.markDropped(droppedEstimate);
            if (recordingGapEstimate_ == 1 || (recordingGapEstimate_ % 30) == 0 || droppedEstimate > 1) {
                std::cerr << "ApertarCore drop[capture-gap]: +"
                          << droppedEstimate
                          << " frame(s) estimate"
                          << " dt_us=" << deltaUs
                          << " nominal_us=" << nominalFrameUs
                          << " total_estimate=" << recordingGapEstimate_
                          << "\n";
            }
        }
    }

    void publishPreviewFrame(libcamera::Request *request)
    {
        if (!previewCallback_ || !previewStream_)
            return;

        libcamera::FrameBuffer *buffer = request->findBuffer(previewStream_);
        if (!buffer || buffer->planes().empty())
            return;

        const libcamera::StreamConfiguration &config = previewStream_->configuration();
        const auto &planes = buffer->planes();
        const libcamera::FrameBuffer::Plane &plane = planes.front();
        const size_t sourcePlaneCount = std::min<size_t>(planes.size(), 3);

        int64_t timestampUs = 0;
        if (auto ts = request->metadata().get(libcamera::controls::SensorTimestamp))
            timestampUs = static_cast<int64_t>(*ts / 1000);
        else
            timestampUs = static_cast<int64_t>(buffer->metadata().timestamp / 1000);

        const uint32_t slotIndex = static_cast<uint32_t>(request->cookie());
        if (publishedPreviewSlots_.find(slotIndex) == publishedPreviewSlots_.end()) {
            PreviewFrameDescriptor registration;
            registration.registration = true;
            registration.slotIndex = slotIndex;
            if (sourcePlaneCount >= 3) {
                bool duplicatedAllPlanes = true;
                for (size_t i = 0; i < sourcePlaneCount; ++i) {
                    registration.planeFds[i] = ::dup(planes[i].fd.get());
                    if (registration.planeFds[i] < 0) {
                        duplicatedAllPlanes = false;
                        break;
                    }
                }
                if (duplicatedAllPlanes)
                    registration.fd = registration.planeFds[0];
                else {
                    for (int &fd : registration.planeFds) {
                        if (fd >= 0) {
                            ::close(fd);
                            fd = -1;
                        }
                    }
                }
            } else {
                registration.fd = ::dup(plane.fd.get());
            }
            if (registration.fd >= 0) {
                registration.width = config.size.width;
                registration.height = config.size.height;
                registration.stride = config.stride;
                registration.captureWidth = settings_.resolution.width;
                registration.captureHeight = settings_.resolution.height;
                registration.size = plane.length;
                registration.fourcc = config.pixelFormat.toString();
                registration.timestampUs = timestampUs;
                registration.frameId = frameCounter_.load(std::memory_order_relaxed);

                const unsigned int yPitch = config.stride;
                const unsigned int chromaPitch = std::max(1u, config.stride / 2);

                if (sourcePlaneCount >= 3) {
                    registration.planeCount = static_cast<int>(sourcePlaneCount);
                    for (size_t i = 0; i < sourcePlaneCount; ++i) {
                        registration.planeOffsets[i] = planes[i].offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                            ? 0
                            : planes[i].offset;
                        registration.planeLengths[i] = planes[i].length;
                    }
                    registration.planePitches[0] = yPitch;
                    registration.planePitches[1] = chromaPitch;
                    registration.planePitches[2] = chromaPitch;
                } else {
                    const uint32_t baseOffset = plane.offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                        ? 0
                        : plane.offset;
                    const unsigned int yHeight = config.size.height;
                    const unsigned int chromaHeight = std::max(1u, config.size.height / 2);

                    registration.planeCount = 3;
                    registration.planeOffsets[0] = baseOffset;
                    registration.planePitches[0] = yPitch;
                    registration.planeLengths[0] = yPitch * yHeight;
                    registration.planeOffsets[1] = baseOffset + registration.planeLengths[0];
                    registration.planePitches[1] = chromaPitch;
                    registration.planeLengths[1] = chromaPitch * chromaHeight;
                    registration.planeOffsets[2] = registration.planeOffsets[1] + registration.planeLengths[1];
                    registration.planePitches[2] = chromaPitch;
                    registration.planeLengths[2] = chromaPitch * chromaHeight;
                }

                publishedPreviewSlots_.insert(slotIndex);
                previewCallback_(std::move(registration));
            }
        }

        PreviewFrameDescriptor frame;
        frame.registration = false;
        frame.slotIndex = slotIndex;
        frame.frameId = frameCounter_.fetch_add(1, std::memory_order_relaxed) + 1;
        frame.width = config.size.width;
        frame.height = config.size.height;
        frame.stride = config.stride;
        frame.captureWidth = settings_.resolution.width;
        frame.captureHeight = settings_.resolution.height;
        frame.size = plane.length;
        frame.fourcc = config.pixelFormat.toString();
        frame.timestampUs = timestampUs;

        if (sourcePlaneCount >= 3) {
            frame.planeCount = static_cast<int>(sourcePlaneCount);
            for (size_t i = 0; i < sourcePlaneCount; ++i) {
                frame.planeFds[i] = planes[i].fd.get();
                frame.planeOffsets[i] = planes[i].offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                    ? 0
                    : planes[i].offset;
                frame.planeLengths[i] = planes[i].length;
            }
            frame.planePitches[0] = config.stride;
            frame.planePitches[1] = std::max(1u, config.stride / 2);
            frame.planePitches[2] = std::max(1u, config.stride / 2);
        } else {
            const uint32_t baseOffset = plane.offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                ? 0
                : plane.offset;
            const uint32_t ySize = config.stride * config.size.height;
            const uint32_t chromaPitch = std::max(1u, config.stride / 2);
            const uint32_t chromaHeight = std::max(1u, config.size.height / 2);

            frame.planeCount = 3;
            frame.planeFds[0] = plane.fd.get();
            frame.planeFds[1] = plane.fd.get();
            frame.planeFds[2] = plane.fd.get();
            frame.planeOffsets[0] = baseOffset;
            frame.planeOffsets[1] = baseOffset + ySize;
            frame.planeOffsets[2] = baseOffset + ySize + (chromaPitch * chromaHeight);
            frame.planePitches[0] = config.stride;
            frame.planePitches[1] = chromaPitch;
            frame.planePitches[2] = chromaPitch;
            frame.planeLengths[0] = ySize;
            frame.planeLengths[1] = chromaPitch * chromaHeight;
            frame.planeLengths[2] = chromaPitch * chromaHeight;
        }

        previewCallback_(std::move(frame));
    }

    bool recordProcessedPreviewFrame(libcamera::Request *request)
    {
        libcamera::Stream *encodeStream = h264Stream_ ? h264Stream_ : previewStream_;
        const bool h264Active = h264Recorder_.active();
        const bool proresActive = proresRecorder_.active();
        if ((!h264Active && !proresActive) || !encodeStream)
            return false;

        libcamera::FrameBuffer *buffer = request->findBuffer(encodeStream);
        if (!buffer || buffer->planes().empty())
            return false;

        auto mappedIt = mappedPreviewBuffers_.find(buffer);
        if (mappedIt == mappedPreviewBuffers_.end() || !mappedIt->second.data)
            return false;

        const libcamera::StreamConfiguration &config = encodeStream->configuration();
        const auto &planes = buffer->planes();
        const size_t sourcePlaneCount = std::min<size_t>(planes.size(), 3);
        const uint32_t width = config.size.width;
        const uint32_t height = config.size.height;
        const uint32_t yPitch = config.stride ? config.stride : width;
        const uint32_t chromaPitch = std::max(1u, yPitch / 2);
        const uint32_t chromaHeight = std::max(1u, height / 2);
        uint32_t planeOffsets[3] = { 0, 0, 0 };
        uint32_t planePitches[3] = { yPitch, chromaPitch, chromaPitch };
        int64_t timestampUs = 0;
        if (auto ts = request->metadata().get(libcamera::controls::SensorTimestamp))
            timestampUs = static_cast<int64_t>(*ts / 1000);
        else
            timestampUs = static_cast<int64_t>(buffer->metadata().timestamp / 1000);

        int64_t frameDurationUs = 0;
        if (auto frameDuration = request->metadata().get(libcamera::controls::FrameDuration);
            frameDuration && *frameDuration > 0) {
            frameDurationUs = normalizeFrameDurationToUs(static_cast<int64_t>(*frameDuration), settings_.fps);
        }

        if (proresActive) {
            // Count camera cadence before encoder backpressure rejects frames.
            trackRecordingCadence(timestampUs, frameDurationUs);
            const auto &plane = planes.front();
            const size_t offset = plane.offset == libcamera::FrameBuffer::Plane::kInvalidOffset ? 0 : plane.offset;
            if (offset > mappedIt->second.mappingLength) return false;
            // Cached CPU reads must be bracketed until the encoder releases the buffer.
            const int cachedFd = cachedProresBuffers_.empty() ? -1 : plane.fd.get();
            if (cachedFd >= 0 && !syncCpuReadBuffer(cachedFd, true)) return false;
            const bool queued = proresRecorder_.enqueueFrame(mappedIt->second.data + offset,
                mappedIt->second.mappingLength - offset, width, height, config.stride, timestampUs,
                [this, request, cachedFd] {
                    if (cachedFd >= 0) syncCpuReadBuffer(cachedFd, false);
                    requeueRequest(request);
                });
            if (!queued && cachedFd >= 0) syncCpuReadBuffer(cachedFd, false);
            if (queued) {
                const auto frameIndex = proresFrameCounter_.fetch_add(1, std::memory_order_relaxed);
                if (frameIndex == 0) gyroRecorder_.setVideoStartTimestampUs(uint64_t(std::max<int64_t>(0, timestampUs)), 0);
                audioRecorder_.observeVideoFrame(timestampUs, frameDurationUs);
            }
            return queued;
        }

        if (sourcePlaneCount >= 3) {
            const int fd = planes.front().fd.get();
            for (size_t i = 0; i < sourcePlaneCount; ++i) {
                if (planes[i].fd.get() != fd)
                    return false;
                planeOffsets[i] = planes[i].offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                    ? 0
                    : planes[i].offset;
            }
        } else {
            const uint32_t baseOffset = planes.front().offset == libcamera::FrameBuffer::Plane::kInvalidOffset
                ? 0
                : planes.front().offset;
            const uint32_t ySize = yPitch * height;
            planeOffsets[0] = baseOffset;
            planeOffsets[1] = baseOffset + ySize;
            planeOffsets[2] = baseOffset + ySize + (chromaPitch * chromaHeight);
        }

        const auto releaseRequest = [this, request]() {
            requeueRequest(request);
        };
        const bool queued = h264Recorder_.enqueueFrame(mappedIt->second.data,
                                         width,
                                         height,
                                         planeOffsets,
                                         planePitches,
                                         timestampUs,
                                         releaseRequest);
        if (queued) {
            const uint64_t frameIndex = h264FrameCounter_.fetch_add(1, std::memory_order_relaxed);
            trackRecordingCadence(timestampUs, frameDurationUs);
            if (frameIndex == 0)
                gyroRecorder_.setVideoStartTimestampUs(static_cast<uint64_t>(std::max<int64_t>(0, timestampUs)), frameIndex);
            return true;
        }
        return false;
    }

    std::unique_ptr<libcamera::CameraManager> cameraManager_;
    bool photoStreamOverride_ = false;
    bool monochromeSensor_ = false;
    std::shared_ptr<libcamera::Camera> camera_;
    std::unique_ptr<libcamera::CameraConfiguration> configuration_;
    std::unique_ptr<libcamera::FrameBufferAllocator> allocator_;
    std::vector<std::unique_ptr<libcamera::FrameBuffer>> cachedProresBuffers_;
    std::vector<std::unique_ptr<libcamera::FrameBuffer>> cachedRawBuffers_;
    libcamera::Stream *previewStream_ = nullptr;
    libcamera::Stream *h264Stream_ = nullptr;
    libcamera::Stream *rawStream_ = nullptr;
    CachedRawStreamInfo rawStreamInfo_;
    std::vector<std::unique_ptr<libcamera::Request>> requests_;
    std::unordered_map<libcamera::FrameBuffer *, MappedPlane> mappedRawBuffers_;
    std::unordered_map<libcamera::FrameBuffer *, MappedPreviewBuffer> mappedPreviewBuffers_;
    libcamera::ControlList pendingControls_;
    // Storage pre-roll (setPrerollFps / prerollMeasure): the fps past the sanitiser, the exact pinned period, and the
    // take's frame count with first/last sensor timestamps. lastFramePeriodUs_ / lastEchoedMinUs_ are the newest
    // FrameDuration and validated FrameDurationLimits[0] the pipeline reported (any frame, preview included).
    std::atomic<double> prerollFpsOverride_{0.0};
    std::atomic<int64_t> prerollPinUs_{0};
    std::atomic<bool> prerollMeasuring_{false};
    std::atomic<uint64_t> prerollFrames_{0};
    std::atomic<int64_t> prerollFirstUs_{0};
    std::atomic<int64_t> prerollLastUs_{0};
    std::atomic<int64_t> lastFramePeriodUs_{0};
    std::atomic<int64_t> lastEchoedMinUs_{0};
    std::atomic<uint64_t> completedFrames_{0};

    // Called from requestComplete under the shared session-settings lock (settings_ is readable).
    void noteFrameForPreroll(libcamera::Request *request)
    {
        if (const auto d = request->metadata().get(libcamera::controls::FrameDuration); d && *d > 0)
            lastFramePeriodUs_.store(normalizeFrameDurationToUs(static_cast<int64_t>(*d), settings_.fps), std::memory_order_release);
        if (const auto e = request->metadata().get(libcamera::controls::FrameDurationLimits); e && e->size() == 2)
            lastEchoedMinUs_.store((*e)[0], std::memory_order_relaxed);
        completedFrames_.fetch_add(1, std::memory_order_release);
    }
    bool longExposureTimingUsed_ = false;
    std::mutex controlsMutex_;
    // Frame-rate phase lock state and the duration to pin on the next request (controlsMutex_).
    FramePhaseLock phaseLock_;
    std::optional<int64_t> phaseLockDurationUs_;
    double lastPhaseErrorUs_ = 0.0;
    bool phaseLockSaturated_ = false;
    // Durations pinned on the last requests. At least as deep as the requests in flight
    // (one per raw buffer: 8 in Clear HDR, APERTAR_RAW_CAMERA_BUFFERS up to 16), or an echo
    // of an older pin reads as saturation.
    std::array<int64_t, 16> recentPhaseLockPins_{};
    size_t recentPhaseLockPinIndex_ = 0;
    // The grid lock's inputs (T57, all controlsMutex_). Q's line time H in µs, read from this camera's subdev at
    // each stream start (0: unknown, whole-µs pins). Whether the base and pre-roll pins are {d, d+1}
    // (settings_.fpsPhaseLock and not photo mode), mirrored for requeueRequest, which cannot read settings_.
    double phaseLockLineUs_ = 0.0;
    bool vblankOnlyPins_ = false;
    // The stretch (design §7.4): decided for the next request (pending), then the pin that request carries
    // (sent), the period its frame gets and whether the IPA has echoed the pin, until FramePhaseLock stops
    // tracking it (forgetPhaseLockStretch). 0: none.
    int64_t phaseLockStretchPendingUs_ = 0;
    int64_t phaseLockStretchSentUs_ = 0;
    int64_t phaseLockStretchNs_ = 0;
    bool phaseLockStretchEchoed_ = false;
    // A request's pin decides the frame this many frames after the request's own (the sensor's VBLANK delay;
    // test 1.5 checks it on the rig from the trace's echo-to-landed distance).
    static constexpr size_t kPhaseLockPinDelayFrames = 2;
    // The period in ns each queued request's FrameDurationLimits gives, by request cookie (0: not in flight);
    // the period of the limits the IPA was given last, which a request without the control keeps; and the
    // periods of the kPhaseLockPinDelayFrames requests completed last, whose pins still act on the next frames.
    std::vector<int64_t> phaseLockRequestPeriodNs_;
    int64_t phaseLockSentPeriodNs_ = 0;
    std::array<int64_t, kPhaseLockPinDelayFrames> phaseLockCompletedNs_{};
    // APERTAR_PHASE_LOCK_LOG for the per-frame trace, and the sensor time it was read at (-1: not yet).
    bool phaseLockTraceOn_ = false;
    int64_t phaseLockTraceReadNs_ = -1;
    mutable std::mutex whiteBalanceMutex_;

    WhiteBalanceMeasurement whiteBalanceMeasured_;
    uint32_t measuredExposureUs_ = 0;
    float measuredAnalogueGain_ = 0;
    std::optional<std::array<float, 9>> measuredCcm_;
    bool warnedMissingWhiteBalance_ = false;
    std::atomic<bool> running_{false};
    bool capturePriorityAdjusted_ = false;
    std::atomic<uint64_t> frameCounter_{0};
    CaptureSettings settings_{};
    uint32_t configuredSensorWidth_ = 0;
    RecordingFormat lastRecordingFormat_ = RecordingFormat::Cdng;
    uint32_t configuredSensorHeight_ = 0;
    DngRecordingQueue recorder_;
    H264PreviewRecorder h264Recorder_;
    ProresRecorder proresRecorder_;
    std::atomic<uint64_t> proresFrameCounter_{0};
    AudioRecordingSession audioRecorder_;
    RecordingClock recordingClock_;
    std::mutex recordingFrameMutex_;
    bool recordingFramesEnabled_ = false;
    // A take of this camera is decided: set in startRecording after its refusals, withdrawn by its failures, and
    // cleared with the gate at the stop (design §6.2 step 5). The phase lock's "recording" (recordingFrameMutex_).
    bool takePending_ = false;
    // A Speed Ramp take changed its fps (applyControls): the phase lock stays released until the take stops, is
    // withdrawn or the stream stops (recordingFrameMutex_).
    bool phaseLockReleasedForRamp_ = false;
    bool waitingForRecordingCadence_ = false;
    int64_t recordingStartBootUs_ = 0;
    // A take on the grid (design 6.2). The stop gate: no frame at or after recordingStopBootUs_ is recorded
    // (recordingFrameMutex_, with stopGateCv_ and stopGateSeen_). The rest is written by the completion thread and
    // read by the stop, which runs after the gate is closed.
    int64_t recordingStopBootUs_ = 0;
    bool stopGateSeen_ = false;
    std::condition_variable stopGateCv_;
    bool takeSlotted_ = false;          // the take has a start_us: slots.txt, first and last slot, Speed Ramp numbering
    takeslots::Rate takeRate_;
    int64_t takeStartUs_ = 0;
    std::filesystem::path takeFolder_;
    TakeInfo *takeInfo_ = nullptr;
    std::string takeUnsyncedReason_;    // NOT SYNCED from the first frame (two frame rates)
    std::atomic<int64_t> firstRecordedTsUs_{0};   // sensor timestamps (us) of the first and last frame of the take
    std::atomic<int64_t> lastRecordedTsUs_{0};
    std::atomic<int64_t> unsyncedFromTsUs_{0};    // the frame where Speed Ramp numbering switched to count
    bool rampCountNumbering_ = false;             // a slotted Speed Ramp take is numbered by count from now on
    int64_t rampSwitchFrame_ = -1;
    uint64_t takeGateFrames_ = 0;       // APERTAR_TEST_DROP_FRAME: frames the gate has passed in this take
    uint64_t testDropFrame_ = 0;
    Mpu6050RecordingSession gyroRecorder_;
    PhotoCaptureWriter photoWriter_;
    mutable std::shared_mutex sessionSettingsMutex_;
    mutable std::mutex photoCaptureMutex_;
    std::atomic<unsigned> photoFramesInFlight_{0};
    std::atomic<bool> recordingStopInProgress_{false};
    std::string stillCaptureError_;
    bool stillExposureActive_ = false;
    bool restoreStillPreviewControls_ = false;
    std::chrono::steady_clock::time_point stillExposureDeadline_{};
    std::deque<PendingPhotoCapture> pendingPhotoCaptures_;
    std::atomic<uint64_t> photoFrameCounter_{0};
    std::unordered_set<uint32_t> publishedPreviewSlots_;
    SensorFamily sensorFamily_ = SensorFamily::Unknown;
    SensorBinning sensorBinning_{};
    std::string dngModel_ = "Generic";
    bool warnedUnsupportedRaw_ = false;
    uint64_t recordingGapEstimate_ = 0;
    bool haveLastRecordingSensorTimestamp_ = false;
    int64_t lastRecordingSensorTimestampUs_ = 0;
    // Speed ramping (T31); see noteFpsChange().
    struct FpsRampEvent {
        int64_t bootUs = 0;
        uint64_t frameIndex = 0;
        double fromFps = 0.0;
        double toFps = 0.0;
        uint32_t shutterUs = 0;
        bool applied = false;          // closed: a frame reached this period, or a later request superseded it
        bool seen = false;             // this period itself was seen on a frame
        uint64_t appliedFrameIndex = 0;
        int64_t frameUs = 0;           // that frame's FrameDuration
        int64_t appliedOffsetUs = 0;   // that frame's sensor time after the take's first frame
    };
    // Experimental audio stretch (request 19): queued by writeFpsRampLog(), started once the
    // WAV is finalised (launchAudioStretch()). Stop path only.
    struct PendingAudioStretch {
        std::string folder;
        double baseFps = 0.0;
        uint64_t frames = 0;
        std::vector<std::pair<uint64_t, int64_t>> points; // applied frame, its sensor offset
    };
    std::optional<PendingAudioStretch> pendingAudioStretch_;
    bool rampStretchAudio_ = false;     // the take's setting, taken at start
    std::mutex rampMutex_;
    std::vector<FpsRampEvent> rampEvents_;
    size_t rampEventsStamped_ = 0;
    int64_t rampGraceUntilUs_ = 0;
    double recordingBaseFps_ = 0.0;
    double rampMinFps_ = 0.0;
    double rampMaxFps_ = 0.0;
    int64_t rampFirstSensorUs_ = 0;     // first recorded frame's sensor time (WAV time 0)
    uint64_t rampFrameCount_ = 0;
    uint64_t rampFirstWallClockUs_ = 0;   // completion thread only
    int64_t rampLastTimestampUs_ = 0;     // completion thread only
    std::atomic<uint64_t> h264FrameCounter_{0};
    uint64_t requeueFailures_ = 0;
    const size_t maxPendingPhotoCaptures_ = 12;
    bool acquired_ = false;
    bool started_ = false;
#else
    // Without libcamera there is no camera to open: the session never starts, so these keep their defaults
    // and the shared accessors (currentSettings, sensorFamily) answer for an idle, unknown sensor.
    CaptureSettings settings_;
    mutable std::shared_mutex sessionSettingsMutex_;
    SensorFamily sensorFamily_ = SensorFamily::Unknown;
#endif

    PreviewCallback previewCallback_;
    AudioLevelCallback audioLevelCallback_;
    RecordingDropWarning &dropWarning_;
    EventCallback exposureEvent_;
    std::mutex mediaWriteEventMutex_;
    bool lastMediaWritesPending_ = false;
    uint64_t mediaWriteRevision_ = 0;

    void emitMediaWriteState()
    {
        // Serialize edges, and never call this while holding the photo queue lock.
        std::lock_guard lock(mediaWriteEventMutex_);
        const bool pending = hasPendingPhotoCaptures();
        if (pending == lastMediaWritesPending_) return;
        lastMediaWritesPending_ = pending;
        ++mediaWriteRevision_;
        if (exposureEvent_)
            exposureEvent_(std::string("{\"event\":\"media_write_state\",\"media_writes_pending\":") +
                           (pending ? "true" : "false") + ",\"media_write_revision\":" +
                           std::to_string(mediaWriteRevision_) + "}");
    }

    void emitStillExposureEvent()
    {
        if (!exposureEvent_) return;
        const auto status = stillExposureStatus();
        std::ostringstream event;
        event << "{\"event\":\"still_exposure\",\"still_exposure_active\":" << (status.active ? "true" : "false")
              << ",\"still_exposure_remaining_seconds\":" << status.remainingSeconds << "}";
        exposureEvent_(event.str());
        emitMediaWriteState();
    }
};

CameraController::CameraController(EventCallback eventCallback, PreviewCallback previewCallback)
    : eventCallback_(std::move(eventCallback))
    , previewCallback_(std::move(previewCallback))
    , recordingDropWarning_([this](bool dropped) {
          if (eventCallback_)
              eventCallback_(std::string("{\"event\":\"recording_health\",\"recording_has_dropped_frames\":")
                             + (dropped ? "true" : "false") + ",\"recording_dropped_frames\":"
                             + std::to_string(recordingDropWarning_.droppedFrames()) + "}");
          // The first drop of a take (a pre-roll's drops never get here: muted). Runs on the writer or copy thread:
          // the hook only flags Core, which stops the take on its own thread.
          if (dropped && droppedFrameHook_)
              droppedFrameHook_();
      })
    , session_(std::make_unique<CameraSession>(
          previewCallback_,
          [this](int level) {
              audioInputLevel_.store(std::clamp(level, 0, 100), std::memory_order_relaxed);
              if (!eventCallback_)
                  return;

              std::ostringstream out;
              out << "{\"event\":\"audio_level\",\"input_level\":"
                  << std::clamp(level, 0, 100)
                  << "}";
              eventCallback_(out.str());
          }, recordingDropWarning_, eventCallback_))
{
    settings_ = loadPersistedCaptureSettings(formatSettings_, stillSettings_);
    modeLadder_ = ladder::fromText(settings_.dynresEnabled, settings_.dynresModes, settings_.dynresAspects, settings_.dynresTdnOff,
                                     settings_.dynresOrder == "manual");
    if (unsupportedRecordingSettings(settings_))
        std::cerr << "ApertarCore: saved recording settings are unavailable on this board; selecting supported recording settings.\n";
    settings_ = supportedRecordingSettings(settings_);
    if (settings_.tuningFile.empty()) {
        if (const char *path = std::getenv("LIBCAMERA_RPI_TUNING_FILE"); path && *path)
            settings_.tuningFile = normalizeTuningFilePath(path);
    }
    if (!settings_.tuningFile.empty()) {
        std::string tuningError;
        if (!validateTuningFilePath(settings_.tuningFile, &tuningError)) {
            std::cerr << "ApertarCore ignoring tuning file: " << tuningError << '\n';
            settings_.tuningFile.clear();
        }
    }
    applyProcessTuningFile(settings_.tuningFile);
}

CameraController::~CameraController()
{
    stop();
    captureSettingsPersister().flush();
}

void CameraController::selectCamera(const std::string &value)
{
    auto &state = cameraSelection();
    std::lock_guard<std::mutex> lock(state.mutex);
    state.value = value;
    state.resolved = false;
    state.cam0Waited = false;
}

bool CameraController::start(const std::string &mediaRoot, bool simulateCamera)
{
    std::lock_guard<std::mutex> lock(mutex_);
    mediaRoot_ = mediaRoot;
    configuredMediaRoot() = mediaRoot;
    simulateCamera_ = simulateCamera;
    state_ = CameraState::Starting;
    applyProcessTuningFile(settings_.tuningFile);

    if (!simulateCamera_ && !session_->start(settings_, &lastError_)) {
        state_ = CameraState::Error;
        return false;
    }

    if (!simulateCamera_ && session_)
        settings_ = session_->currentSettings();
    else if (simulateCamera_)
        settings_ = sanitizeSettingsForSensor(settings_, SensorFamily::Unknown);
    followDriverCropSizes(modeLadder_.rungs);   // after the startup probe, which the session start ran
    if (!modeLadder_.rungs.empty())
        settings_.dynresModes = ladder::modesText(modeLadder_.rungs);

    if (simulateCamera_)
        constrainExposureMetering(settings_, std::getenv("LIBCAMERA_RPI_TUNING_FILE")
            ? activeTuningExposureMeteringModes() : 7);

    state_ = CameraState::Ready;
    lastError_.clear();
    persistSettingsLocked();
    emitSettingsEventLocked();
    return true;
}

void CameraController::stop()
{
    stopTimelapse();

    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == CameraState::Offline)
        return;

    if (recording_ && rampTakeChanged_ && session_ && !simulateCamera_) {
        // A ramp take ended by shutdown: close it like record_stop so fps-ramp.txt
        // is written and the start rate, not a mid-ramp one, is persisted.
        session_->stopRecording();
        recording_ = false;
        restoreFpsAfterRampLocked();
    }
    recording_ = false;
    state_ = CameraState::Stopping;

    if (session_)
        session_->stop();

    state_ = CameraState::Offline;
}

bool CameraController::enterStandby()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == CameraState::Standby)
        return true;
    if (recording_ || timelapseActive() || state_ != CameraState::Ready) {
        setErrorLocked("Stop recording and timelapse before entering standby.");
        return false;
    }
    // Drain still writes before releasing the camera; never discard a pending photo.
    if (session_ && !simulateCamera_) {
        if (session_->hasPendingPhotoCaptures()) {
            setErrorLocked("Wait for the still capture to finish before entering standby.");
            return false;
        }
        session_->stop();
    }
    state_ = CameraState::Standby;
    lastError_.clear();
    if (eventCallback_)
        eventCallback_("{\"event\":\"standby\",\"standby\":true}");
    return true;
}

bool CameraController::wakeFromStandby()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != CameraState::Standby)
        return state_ == CameraState::Ready;
    if (!simulateCamera_ && session_ && !session_->start(settings_, &lastError_)) {
        // Keep the wake action available after a failure, rather than showing a dead UI.
        return false;
    }
    if (!simulateCamera_ && session_)
        settings_ = session_->currentSettings();
    state_ = CameraState::Ready;
    lastError_.clear();
    emitSettingsEventLocked();
    if (eventCallback_)
        eventCallback_("{\"event\":\"standby\",\"standby\":false}");
    return true;
}

bool CameraController::setResolution(Resolution resolution)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change the resolution.");
        return false;
    }
    const bool ladderWasActive = ladderActiveForLocked(settings_);   // a manual pick pins the mode (ladderOverride_)
    const CaptureSettings home = inRecordFormat(settings_);   // a manual pick records in the Record format, not a step's

    if (!validateResolution(resolution))
        return false;

    const SensorFamily sensorFamily = (!simulateCamera_ && session_)
        ? session_->sensorFamily()
        : SensorFamily::Unknown;
    CaptureSettings current = sanitizeSettingsForSensor(home, sensorFamily, (!simulateCamera_ && session_ && session_->monochromeSensor()));
    if (sensorFamily == SensorFamily::Imx585) {
        // An explicit size must be a mode of the current class (bit depth, Clear HDR); derived changes
        // (bit depth, Clear HDR) take the nearest row in the sanitiser, except Clear HDR on: setClearHdr starts at 3840x2160.
        const auto cls = apertar::imx585::classFor(current.rawBitDepth, current.clearHdr);
        const Resolution wanted = driverCropResolution(cls, imx585AliasResolution(resolution));
        if (!apertar::imx585::find(cls, wanted.width, wanted.height)) {
            setErrorLocked(wanted.toString() + " is not a mode of the IMX585 at " + std::to_string(current.rawBitDepth) +
                           "-bit" + (current.clearHdr ? " Clear HDR." : "."));
            return false;
        }
    }
    CaptureSettings requested = home;
    requested.resolution = resolution;
    requested = sanitizeSettingsForSensor(requested, sensorFamily, (!simulateCamera_ && session_ && session_->monochromeSensor()));
    if (current.resolution.width == requested.resolution.width &&
        current.resolution.height == requested.resolution.height) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    CaptureSettings next = home;
    next.resolution = resolution;
    const bool overrideBefore = ladderOverride_;
    ladderOverride_ = ladderWasActive || overrideBefore;   // pinned until the next fps change
    if (!applySettingsLocked(next, true)) {
        ladderOverride_ = overrideBefore;
        return false;
    }
    rememberLadderPickLocked();
    return true;
}

namespace {
long ladderPickKey(double fps) { return std::lround(fps * 1000.0); }
}

// After a hand pick (set_resolution / set_raw_bit_depth / set_clear_hdr) that overrides an active ladder: remember the
// mode and Log for the fps it was made at.
void CameraController::rememberLadderPickLocked()
{
    if (!ladderOverride_ || !modeLadder_.enabled || settings_.photoModeEnabled)
        return;
    LadderPick pick;
    pick.resolution = settings_.resolution;
    pick.rawBitDepth = settings_.rawBitDepth;
    pick.clearHdr = settings_.clearHdr;
    pick.cdngLog = settings_.cdngLog;
    ladderPicks_[ladderPickKey(settings_.fps)] = pick;
}

// An fps change between takes: when the operator picked a mode by hand at this fps, requested gets that mode (in the
// Record format, with the Log of the pick) and the override is on again. True when a pick applies; *changed says whether
// its mode differs from the running one.
bool CameraController::ladderPickForLocked(double fps, CaptureSettings &requested, bool *changed)
{
    if (!modeLadder_.enabled) {
        ladderPicks_.clear();
        return false;
    }
    const auto found = ladderPicks_.find(ladderPickKey(fps));
    if (found == ladderPicks_.end() || !ladderActiveForLocked(settings_))
        return false;
    const LadderPick &pick = found->second;
    CaptureSettings next = inRecordFormat(settings_);
    next.fps = fps;
    const bool wasClearHdr = next.clearHdr;
    next.resolution = pick.resolution;
    next.rawBitDepth = pick.rawBitDepth;
    next.clearHdr = pick.clearHdr;
    next.cdngLog = pick.cdngLog;
    applyClearHdrCompression(next, wasClearHdr);
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    const CaptureSettings kept = sanitizeSettingsForSensor(next, family, (!simulateCamera_ && session_ && session_->monochromeSensor()));
    if (kept.resolution.width != pick.resolution.width || kept.resolution.height != pick.resolution.height ||
        kept.rawBitDepth != pick.rawBitDepth || kept.clearHdr != pick.clearHdr) {
        ladderPicks_.erase(found);   // the pick no longer runs in this format: the ladder decides
        return false;
    }
    requested = next;
    ladderOverride_ = true;
    *changed = settings_.resolution.width != next.resolution.width || settings_.resolution.height != next.resolution.height ||
           settings_.rawBitDepth != next.rawBitDepth || settings_.clearHdr != next.clearHdr ||
           settings_.recordingFormat != next.recordingFormat || settings_.cdngCompression != next.cdngCompression ||
           settings_.cdngLog != next.cdngLog;
    return true;
}

bool CameraController::setFps(double fps)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const bool rampingTake = recording_ && std::abs(fps - settings_.fps) > 0.0001;
    if (rampingTake) {
        // Speed ramping (T31): a raw take may change rate when the operator turned
        // it on. H.264/ProRes carry one rate in their container and model the WAV
        // end from it, so those takes keep the old rule.
        if (!settings_.fpsSpeedRamp) {
            setErrorLocked("Stop recording before changing FPS, or enable FPS ramping (set_fps_speed_ramp) for cDNG/MLV takes.");
            return false;
        }
        if (isProcessedVideoFormat(settings_.recordingFormat) || settings_.photoModeEnabled) {
            setErrorLocked("FPS ramping works in cDNG and MLV takes.");
            return false;
        }
    }
    if (fps <= 0.0 || fps > 280.0) {
        setErrorLocked("FPS must be between 0 and 280.");
        return false;
    }

    const SensorFamily sensorFamily = (!simulateCamera_ && session_)
        ? session_->sensorFamily()
        : SensorFamily::Unknown;
    CaptureSettings requested = settings_;
    requested.fps = fps;
    if (!recording_)
        ladderOverride_ = false;   // an fps change ends a Clear HDR override; the ladder picks the rung again
    // A mode picked by hand at this fps comes back; else the ladder picks the rung (T34, outside a take).
    bool rungChange = false;
    if (recording_ || !ladderPickForLocked(fps, requested, &rungChange))
        rungChange = ladderRewriteLocked(requested);
    requested = sanitizeSettingsForSensor(requested, sensorFamily, (!simulateCamera_ && session_ && session_->monochromeSensor()));
    double effectiveFps = requested.fps;
    if (recording_ && ladderActiveForLocked(settings_)) {      // T34: one ceiling per rung, also in a take
        CaptureSettings fields = settings_;
        fillLadderFieldsLocked(fields);
        if (fields.ladderRung > 0 && fields.fpsTakeMax > 0.0)
            effectiveFps = std::min(effectiveFps, fields.fpsTakeMax);
    }

    if (!rungChange && std::abs(settings_.fps - effectiveFps) < 0.0001) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    // A ramp step is take-scoped: the UI hears it, the settings file does not
    // (Cinemate ff59dd8: a take's value must not become the operator's target).
    return applyFpsStepLocked(effectiveFps, rampingTake, /*commit=*/!rampingTake, rungChange ? &requested : nullptr);
}

bool CameraController::ladderStepInTake(double fps) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_ || !settings_.fpsSpeedRamp || settings_.photoModeEnabled ||
        isProcessedVideoFormat(settings_.recordingFormat) || !ladderActiveForLocked(settings_) ||
        std::abs(fps - settings_.fps) < 0.0001)
        return false;
    // Only when the running resolution cannot hold it: a ramp inside the mode's range stays one clip (a ramp down
    // returns to a better resolution after the take, restoreFpsAfterRampLocked).
    // The step's threshold (not its sensor ceiling) says whether the running mode is the one for that fps.
    // A ramp never changes the recording format: a step in another format is not a candidate here.
    std::vector<ladder::Candidate> running = candidatesLocked(modeLadder_, settings_);
    double runningCap = 0.0;
    for (const ladder::Candidate &c : running)
        if (c.usable && candidateIsRunning(c, settings_)) {
            runningCap = c.cap;
            break;
        }
    if (runningCap <= 0.0 || fps <= runningCap + 0.0001)
        return false;
    CaptureSettings probe = settings_;
    probe.fps = fps;
    std::vector<ladder::Candidate> candidates = candidatesLocked(modeLadder_, probe);
    for (ladder::Candidate &c : candidates)
        if (!candidateFormatIsRunning(c, settings_))
            c.usable = false;
    const int index = ladder::chooseMode(candidates, fps, modeLadder_.manualOrder);
    if (index < 0)
        return false;
    return !candidateIsRunning(candidates[static_cast<size_t>(index)], settings_);
}

bool CameraController::applyFpsStepLocked(double effectiveFps, bool rampingTake, bool commit, const CaptureSettings *rung)
{
    CaptureSettings next = settings_;
    // Cinemate's shutter_a_sync_mode: 0 keeps the angle (the rescale below), 1 keeps
    // the exposure time. Only the ramp setting selects the second; auto shutter and
    // long-exposure stills are left to their own controllers either way.
    const bool keepExposure = next.fpsSpeedRamp && next.fpsSpeedRampKeepExposure;
    bool shutterClamped = false;
    if (!next.shutterAuto && !(next.photoModeEnabled && next.longExposureEnabled)) {
        if (!keepExposure) {
            next.shutterUs = shutterUsForPreservedAngle(next.shutterUs, next.fps, effectiveFps);
        } else {
            // The IPA would shorten an exposure longer than the new frame on its own
            // (libcamera agc_channel limitExposureTime); clamp it here so the setting,
            // the UI and the DNG agree with the sensor, and remember what the operator
            // asked for so a ramp back down returns to it (Cinemate's
            // exposure_time_nominal). The sensor's own ceiling is a few lines less
            // than the frame; the DNG carries the real ExposureTime either way.
            if (rampNominalShutterUs_ == 0)
                rampNominalShutterUs_ = next.shutterUs;
            const uint32_t frameUs = static_cast<uint32_t>(std::max(1.0, std::floor(1000000.0 / effectiveFps)));
            next.shutterUs = std::min(rampNominalShutterUs_, frameUs);
            shutterClamped = next.shutterUs < rampNominalShutterUs_;
        }
    }
    next.fps = effectiveFps;
    if (rung) {   // T34: the FPS moved the camera to another rung; one reconfigure applies the whole mode
        std::cerr << "ApertarCore mode ladder: " << ladder::label(ladder::modeRung(rung->resolution.width, rung->resolution.height,
                                                                                     rung->rawBitDepth, rung->clearHdr))
                  << " at " << effectiveFps << " fps\n";
        next.resolution = rung->resolution;
        next.rawBitDepth = rung->rawBitDepth;
        next.clearHdr = rung->clearHdr;
        next.recordingFormat = rung->recordingFormat;   // the step's own format (applyRungFormat)
        next.cdngCompression = rung->cdngCompression;
        next.lossyDngRatio = rung->lossyDngRatio;
        next.proresProfile = rung->proresProfile;       // a ProRes step's profile
        next.recordChoice = rung->recordChoice;         // the Record format stays the operator's (ladderRewriteLocked)
        next.cdngLog = rung->cdngLog;                   // the step's own Log, else the camera's (ladderRewriteLocked)
        next.previewTdn = rung->previewTdn;             // the TDN option's choice for the mode
        next.dynresTdnRestore = rung->dynresTdnRestore;
    }
    if (rampingTake) {
        rampTakeChanged_ = true;
        std::cerr << "ApertarCore fps ramp: " << settings_.fps << " -> " << effectiveFps
                  << " fps shutter_us=" << next.shutterUs
                  << " policy=" << (keepExposure ? "exposure" : "angle")
                  << (shutterClamped ? " (shutter clamped to the frame)" : "") << "\n";
    }
    const bool applied = applySettingsLocked(next, rung != nullptr, commit);
    if (applied && !commit)
        emitSettingsEventLocked();
    return applied;
}

// After a take that ramped, go back to the rate it started with (and persist
// that), so the next take does not inherit a mid-ramp value.
void CameraController::restoreFpsAfterRampLocked()
{
    if (!rampTakeChanged_)
        return;
    rampTakeChanged_ = false;
    if (!settings_.fpsSpeedRampReturn) {
        // "Stay": the FPS the ramp ended on is the operator's FPS now, if the mode it is in
        // after the take accepts it. Same checks as a normal setFps outside a take: no rung
        // change, and the sensor sanitiser (mode and lossless ceilings) leaves it as it is.
        const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
        CaptureSettings probe = settings_;
        const bool rungChange = ladderRewriteLocked(probe);
        probe = sanitizeSettingsForSensor(probe, family, (!simulateCamera_ && session_ && session_->monochromeSensor()));
        const bool valid = !rungChange && std::abs(probe.fps - settings_.fps) < 0.0001;
        if (valid) {
            // Ramp steps were not persisted during the take: write the file, tell every UI.
            std::cerr << "ApertarCore fps ramp: take ended at " << settings_.fps << " fps, keeping it\n";
            persistSettingsLocked();
            emitSettingsEventLocked();
            return;
        }
        if (rungChange && state_ == CameraState::Ready) {   // not on the shutdown path
            // Dynamic resolution: the FPS the ramp ended on belongs to another mode (a ramp down ends where a
            // better resolution holds it). Keep the FPS and move to that mode now, between takes, as setFps would.
            std::cerr << "ApertarCore fps ramp: take ended at " << settings_.fps
                      << " fps, keeping it in the mode Dynamic resolution picks for it\n";
            ladderOverride_ = false;
            if (applyFpsStepLocked(probe.fps, false, true, &probe))
                return;
            std::cerr << "ApertarCore fps ramp: mode change failed: " << lastError_ << "\n";
        }
        std::cerr << "ApertarCore fps ramp: take ended at " << settings_.fps
                  << " fps, not valid for the mode, restoring " << rampTakeBaseFps_ << "\n";
    }
    if (rampTakeBaseFps_ <= 0.0)
        return;
    if (std::abs(settings_.fps - rampTakeBaseFps_) < 0.0001) {
        // Back at the start rate; another setting may have persisted a mid-ramp
        // value meanwhile, so write the file once more.
        persistSettingsLocked();
        return;
    }
    std::cerr << "ApertarCore fps ramp: take ended at " << settings_.fps << " fps, restoring "
              << rampTakeBaseFps_ << "\n";
    if (!applyFpsStepLocked(rampTakeBaseFps_, false, true))
        std::cerr << "ApertarCore fps ramp: restore failed: " << lastError_ << "\n";
}

// ---- Mode ladder (T34) ---------------------------------------------------------------------
// The FPS picks the sensor mode: the first enabled mode, best first, whose cap in the table of known limits
// holds it. The mode changes between takes only; ModeLadder.hpp holds the logic, this is the part that needs the
// sanitiser and the camera.

// What the ladder knows about each rung of `ladder` in base's format and compression.
std::vector<ladder::RungState> CameraController::ladderStatesLocked(const ladder::Ladder &ladder,
                                                                    const CaptureSettings &base) const
{
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    const auto keeps = [&](CaptureSettings probe, const ladder::Rung &rung) {
        probe.photoModeEnabled = false;
        probe.resolution = Resolution{ rung.width, rung.height };
        probe.rawBitDepth = rung.bits;
        probe.clearHdr = rung.clearHdr;
        applyRungFormat(probe, rung);                       // the step's own format
        probe.fps = 280.0;                                  // ask for the most; the sanitiser answers the ceiling
        const CaptureSettings kept = sanitizeSettingsForSensor(probe, family, (!simulateCamera_ && session_ && session_->monochromeSensor()));
        // ProRes and H.264 are 10-bit sensor modes: the sanitiser moves any other mode, so it does not keep it.
        const bool same = kept.resolution.width == rung.width && kept.resolution.height == rung.height &&
            kept.rawBitDepth == rung.bits && kept.clearHdr == rung.clearHdr && kept.recordingFormat == probe.recordingFormat &&
            !unsupportedRecordingSettings(kept);
        return std::make_pair(same, same ? kept.fps : 0.0);   // the sanitiser has applied the lossless limit
    };
    std::vector<ladder::RungState> states;
    for (const auto &rung : ladder.rungs) {
        CaptureSettings reference = base;                   // uncompressed cDNG: a mode of this sensor at all?
        reference.recordingFormat = RecordingFormat::Cdng;
        reference.cdngCompression = CdngCompression::Uncompressed;
        reference.recordChoice.reset();
        ladder::Rung bare = rung;
        bare.formatSet = "none";
        const bool valid = keeps(reference, bare).first;
        const auto [usable, ceiling] = keeps(base, rung);
        states.push_back({ valid, valid && usable, ceiling });
    }
    return states;
}

// The binning of a mode: the probe's, else the IMX585 table's, else 1.
uint32_t CameraController::modeBinningLocked(const ladder::Rung &rung) const
{
    SensorMode probed;
    if (probedModeLocked(rung, &probed))
        return std::max<uint32_t>(probed.binning, 1);
    if (const auto *row = apertar::imx585::find(apertar::imx585::classFor(rung.bits, rung.clearHdr), rung.width, rung.height))
        return row->binned ? 2 : 1;
    return 1;
}

sustained::Mode CameraController::limitModeLocked(const ladder::Rung &rung) const
{
    sustained::Mode mode;
    mode.width = rung.width;
    mode.height = rung.height;
    mode.hdr = rung.clearHdr;
    mode.bits = rung.bits;
    mode.binned = modeBinningLocked(rung) > 1;
    return mode;
}

sustained::Context CameraController::limitContextLocked(const CaptureSettings &settings) const
{
    sustained::Context context = ladderContext_;
    // BCM2712 (Pi 5, CM5) is the one board measured; a simulated camera stands for it.
    context.board = simulateCamera_ || recordingCapabilities().rawCompression ? sustained::Board::Pi5 : sustained::Board::Other;
    context.tdn = settings.previewTdn && !(modeLadder_.tdnOff && !recording_);   // with the option on, TDN goes off before a 4K mode runs
    context.lock = settings.fpsPhaseLock;
    context.log = settings.cdngLog != CdngLog::Off;
    return context;
}

// The context of one step: the camera's, with the step's own Log when it sets one and its format can carry Log.
sustained::Context CameraController::stepContextLocked(const sustained::Context &context, const ladder::Rung &rung,
                                                        RecordingFormat format) const
{
    sustained::Context out = context;
    if (rung.log >= 0 && cdngLogAvailable(format))
        out.log = rung.log != 0;
    return out;
}

// The modes Dynamic resolution may use: the enabled list, or while it is empty every full-frame mode of the sensor
// (the IMX477: its 2K modes).
std::vector<ladder::Rung> CameraController::enabledModesLocked(const ladder::Ladder &list) const
{
    // Saved rungs this sensor lacks belong to another sensor: skipped here (they stay in the saved text); with no
    // rung of this sensor left, the list stands for the default list, as an empty one does.
    if (!list.rungs.empty()) {
        std::vector<ladder::Rung> native = ladder::nativeRungs(list, ladderStatesLocked(list, settings_));
        if (!native.empty())
            return native;
    }
    const std::vector<ladder::Rung> pool = poolModesLocked();
    // IMX477: the 2K modes (2x2 binned, 2028 wide, the whole width), 12-bit before 10-bit, in every frame shape. Its
    // full window is 4:3, so the full-window default below has nothing in the 16:9 or wider shapes it records.
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    if (family == SensorFamily::Imx477) {
        std::vector<ladder::Rung> twoK;
        for (const auto &rung : pool)
            if (rung.width == 2028)
                twoK.push_back(rung);
        std::stable_sort(twoK.begin(), twoK.end(), [](const ladder::Rung &a, const ladder::Rung &b) { return a.bits > b.bits; });
        if (!twoK.empty())
            return twoK;
    }
    const auto window = [this](const ladder::Rung &r) { const double b = modeBinningLocked(r); return double(r.width) * r.height * b * b; };
    double full = 0.0;
    for (const auto &rung : pool)
        full = std::max(full, window(rung));
    std::vector<ladder::Rung> full_window;
    double largest = 0.0;
    for (const auto &rung : pool)
        if (window(rung) >= full) {
            full_window.push_back(rung);
            largest = std::max(largest, double(rung.width) * rung.height);
        }
    // The default order never drops the resolution and then raises it again: Clear HDR (16, then 12-bit) only at the
    // largest size, SDR 12-bit at every size, and 10-bit only once the resolution has dropped. The picture gives up
    // bit depth and Clear HDR first, then resolution, then the last bit depth.
    const bool smallerSdr = std::any_of(full_window.begin(), full_window.end(), [&](const ladder::Rung &r) {
        return !r.clearHdr && double(r.width) * r.height < largest;
    });
    std::vector<ladder::Rung> modes;
    for (const auto &rung : full_window) {
        const bool largestSize = double(rung.width) * rung.height >= largest;
        if (rung.clearHdr && !largestSize)
            continue;
        if (!rung.clearHdr && rung.bits == 10 && largestSize && smallerSdr)
            continue;
        modes.push_back(rung);
    }
    return modes;
}

// Each enabled mode of the running frame shape with what the sanitiser keeps and what the table lets it serve.
std::vector<ladder::Candidate> CameraController::candidatesLocked(const ladder::Ladder &list, const CaptureSettings &base) const
{
    const std::vector<ladder::Rung> modes = enabledModesLocked(list);
    const sustained::Context context = limitContextLocked(base);
    const auto window = [this](const ladder::Rung &r) { const double b = modeBinningLocked(r); return double(r.width) * r.height * b * b; };
    double full = 0.0;
    for (const auto &rung : poolModesLocked())
        full = std::max(full, window(rung));
    for (const auto &rung : modes)
        full = std::max(full, window(rung));
    const double aspect = base.resolution.height ? double(base.resolution.width) / base.resolution.height : 0.0;
    std::vector<ladder::Candidate> out;
    for (const ladder::Rung &rung : modes) {
        // A step never changes the frame shape.
        if (aspect > 0.0 && std::abs(double(rung.width) / rung.height / aspect - 1.0) > 0.02)
            continue;
        const sustained::Mode mode = limitModeLocked(rung);
        const RecordingFormat kind = rung.formatSet.empty() ? recordChoiceOf(base).format : recordingFormatOfWord(rung.formatSet);
        const sustained::Context stepContext = stepContextLocked(context, rung, kind);   // the step's own Log
        const sustained::Limit row = sustained::limitFor(stepContext, mode);
        ladder::Candidate c;
        c.mode = rung;
        c.mode.compression = !recordingCapabilities().rawCompression ? "none" : row.found ? row.compression : "";   // no lossless on this board
        if (!recordingCapabilities().rawCompression && ladder::isRawCompressionWord(c.mode.formatSet))
            c.mode.formatSet.clear();
        c.format = stepFormatWord(base, c.mode);   // the step's own, else the Record format's (cDNG: the table's compression)
        ladder::Ladder single;
        single.rungs.push_back(c.mode);
        const ladder::RungState state = ladderStatesLocked(single, base).front();   // the ceiling in the step's format
        c.usable = state.usable;
        c.crop = window(rung) < full;
        double table = 0.0;
        if (state.usable)
            table = tableCoversFormat(c.format)
                ? sustained::capFor(stepContext, mode, state.modeCeiling, c.format == "mlv" ? nullptr : c.format.c_str()).fps
                : sustained::stepDown(state.modeCeiling);   // ProRes, H.264: the sensor's ceiling in that format
        c.cap = ladder::stepCap(rung, state.usable, state.modeCeiling, table);   // the operator's UPTO, else the table
        c.ceiling = state.usable ? std::max(state.modeCeiling, 0.0) : 0.0;       // the sensor's limit, which the sanitiser holds
        out.push_back(c);
    }
    return out;
}

// Active: switched on, video (not stills), and at least one step this sensor and its format can run.
bool CameraController::ladderActiveForLocked(const CaptureSettings &base) const
{
    return modeLadder_.enabled && !ladderOverride_ && !base.photoModeEnabled &&
           ladder::chooseMode(candidatesLocked(modeLadder_, base), 0.0, modeLadder_.manualOrder) >= 0;
}

// Puts the mode for next's FPS into next, before the caller's one apply: the first of the table's order that
// reaches it, else the one with the highest threshold (the fps is kept: the table's numbers are information). True when
// that changes next's mode. Never in a take.
bool CameraController::ladderRewriteLocked(CaptureSettings &next) const
{
    if (recording_ || !ladderActiveForLocked(next))
        return false;
    const std::vector<ladder::Candidate> candidates = candidatesLocked(modeLadder_, next);
    const int index = ladder::chooseMode(candidates, next.fps, modeLadder_.manualOrder);
    if (index < 0)
        return false;
    const ladder::Candidate &pick = candidates[static_cast<size_t>(index)];
    const ladder::Rung &rung = pick.mode;
    const std::string formatBefore = formatWordOf(next);
    bool changed = next.resolution.width != rung.width || next.resolution.height != rung.height ||
        next.rawBitDepth != rung.bits || next.clearHdr != rung.clearHdr;
    const ladder::TdnChoice tdn = ladder::tdnForMode(modeLadder_.tdnOff, !limitModeLocked(rung).binned, next.previewTdn,
                                                      next.dynresTdnRestore);
    changed = changed || tdn.tdn != next.previewTdn;   // the apply then restarts the pipeline on the other tuning file
    next.previewTdn = tdn.tdn;
    next.dynresTdnRestore = tdn.restore;
    next.resolution = Resolution{ rung.width, rung.height };
    next.rawBitDepth = rung.bits;
    next.clearHdr = rung.clearHdr;
    applyRungFormat(next, rung);
    // A format change needs a pipeline restart, like a mode change (F7: never inside a take, and this runs between takes only).
    changed = changed || formatWordOf(next) != formatBefore;
    // The step's own Log (only where the format can carry it); auto leaves the camera's.
    if (rung.log >= 0 && cdngLogAvailable(next.recordingFormat)) {
        const CdngLog log = rung.log ? CdngLog::Auto : CdngLog::Off;
        changed = changed || next.cdngLog != log;
        next.cdngLog = log;
    }
    // The threshold only chose the mode: the asked fps stays, bounded by the mode's own sensor ceiling (the sanitiser's).
    if (pick.ceiling > 0.0)
        next.fps = std::min(next.fps, pick.ceiling);
    return changed;
}

// Puts the mode back in step with the table when a lever or the storage changed under the fps in use: the rewrite
// above as one apply, between takes only. A take that is running finishes first; its stop path calls this, and the
// limit line says so meanwhile. True when it applied (and so sent the settings event).
bool CameraController::ladderReapplyLocked()
{
    if (recording_ || prerollTake_ || state_ != CameraState::Ready)
        return false;
    CaptureSettings next = settings_;
    const bool modeChanged = ladderRewriteLocked(next);
    if (!modeChanged && next.recordingFormat == settings_.recordingFormat && next.cdngCompression == settings_.cdngCompression &&
        next.lossyDngRatio == settings_.lossyDngRatio && next.proresProfile == settings_.proresProfile && next.cdngLog == settings_.cdngLog &&
        std::abs(next.fps - settings_.fps) < 0.0001)
        return false;
    std::cerr << "ApertarCore mode ladder: " << ladder::label(ladder::modeRung(next.resolution.width, next.resolution.height, next.rawBitDepth,
                                                                         next.clearHdr))
              << " at " << next.fps << " fps, the limits changed\n";
    if (applySettingsLocked(next, modeChanged && modeRestartNeeded(next, settings_)))
        return true;
    std::cerr << "ApertarCore mode ladder: the new mode was not applied: " << lastError_ << "\n";
    return false;
}

// The resolution picker (get_state resolution_options) for the running sensor, format and bit depth, so the UIs build
// it from Core: the IMX283's bases from Imx283Modes.hpp (5.4K, 2.7K, 1.8K at 12-bit; 5.4K, 4K at 10-bit; ProRes and
// H.264 the 2x2 readout, as the sanitiser). With Activated sensor modes of this sensor among them, those and the running
// size; with none, every mode. Other sensors: empty, the UIs keep their own lists.
void CameraController::fillResolutionOptionsLocked(CaptureSettings &out) const
{
    out.resolutionOptions.clear();
    out.resolutionOptionsActivated = false;
    out.rawBitDepthOptions.clear();
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    if (family != SensorFamily::Imx283)
        return;
    const bool processedVideo = !out.photoModeEnabled && isProcessedVideoFormat(out.recordingFormat);
    const uint32_t bits = processedVideo ? 12u : (out.rawBitDepth == 10u ? 10u : 12u);
    const uint32_t binning = processedVideo ? 2u : 0u;
    std::vector<ladder::Rung> native;
    if (!modeLadder_.rungs.empty())
        native = ladder::nativeRungs(modeLadder_, ladderStatesLocked(modeLadder_, settings_));
    const auto activated = [&](const imx283::Mode &mode) {
        return std::any_of(native.begin(), native.end(), [&](const ladder::Rung &rung) {
            return !rung.clearHdr && rung.bits == mode.bits && rung.width == mode.width && rung.height == mode.height;
        });
    };
    // The Sensor Bit Depth choices in a raw format: the depths with an activated mode (none activated: the UIs' rules).
    if (!processedVideo)
        for (const uint32_t depth : { 12u, 10u })
            if (!imx283::choices(depth, 0u, activated).empty())
                out.rawBitDepthOptions.push_back(depth);
    std::vector<imx283::Choice> choices = imx283::choices(bits, binning, activated);
    out.resolutionOptionsActivated = !choices.empty();
    if (out.resolutionOptionsActivated)
        choices = imx283::choices(bits, binning, [&](const imx283::Mode &mode) {
            return activated(mode) || (mode.width == out.resolution.width && mode.height == out.resolution.height);
        });
    else
        choices = imx283::choices(bits, binning, [](const imx283::Mode &) { return true; });
    for (const imx283::Choice &choice : choices) {
        ResolutionChoice entry;
        entry.label = choice.base->label;
        const bool full = std::any_of(choice.sizes.begin(), choice.sizes.end(), [&](const imx283::Size &size) {
            return size.width == choice.base->width && size.height == choice.base->height;
        });
        entry.value = full ? Resolution{choice.base->width, choice.base->height}
                           : Resolution{choice.sizes.front().width, choice.sizes.front().height};
        for (const imx283::Size &size : choice.sizes)
            entry.sizes.emplace_back(Resolution{size.width, size.height}, imx283::ratioLabel(size.width, size.height));
        out.resolutionOptions.push_back(std::move(entry));
    }
}

// The derived state fields (never persisted): the thresholds in the table's order as ladder_tops; fps_max is the
// highest sensor ceiling of the usable steps, fps_take_max the running mode's own ceiling (the thresholds only choose
// the mode, they are not caps). fpsMax must already hold the mode's own ceiling.
void CameraController::fillLadderFieldsLocked(CaptureSettings &out) const
{
    out.fpsTakeMax = out.fpsMax;
    out.ladderRung = 0;
    out.ladderEnabled = modeLadder_.enabled;
    out.ladderOverride = ladderOverride_ && modeLadder_.enabled;
    out.ladderTops.clear();
    out.ladderText.clear();
    fillResolutionOptionsLocked(out);
    const bool covered = !out.photoModeEnabled;   // every video format: ProRes and H.264 steps are steps too
    std::vector<ladder::Candidate> candidates;
    if (covered)
        candidates = candidatesLocked(modeLadder_, out);
    out.ladderCount = static_cast<uint32_t>(covered ? candidates.size() : enabledModesLocked(modeLadder_).size());
    out.ladderActive = modeLadder_.enabled && !ladderOverride_ && covered && ladder::chooseMode(candidates, 0.0, modeLadder_.manualOrder) >= 0;
    // ProRes and H.264 name both depths: "2736\u00d71540 \u00b7 Sensor 12-bit \u00b7 ProRes 422 HQ 10-bit". A raw file keeps the
    // sensor's depth, so raw formats name it once.
    const bool processed = isProcessedVideoFormat(out.recordingFormat);
    const std::string base = !covered ? std::string()
        : std::to_string(out.resolution.width) + "\u00d7" + std::to_string(out.resolution.height) + " \u00b7 " +
          (processed ? "Sensor " : "") + (out.clearHdr ? "Clear HDR " : "") + std::to_string(out.rawBitDepth) + "-bit";
    const std::string format = compressionLabel(out) + (out.recordingFormat == RecordingFormat::Prores ? " 10-bit"
                                                        : out.recordingFormat == RecordingFormat::H264 ? " 8-bit" : "");
    if (!out.ladderActive) {
        if (!base.empty())
            out.ladderText = base + " \u00b7 " + format +
                             (modeLadder_.enabled ? (ladderOverride_ ? " (ladder overridden)" : "") : " (ladder off)");
        // A mode picked by hand: an FPS change between takes ends the override (setFps) and the ladder picks the mode
        // again, so the FPS choices reach the top of the ladder, not the ceiling of this mode (the encoder stopped at 30, not 33).
        if (modeLadder_.enabled && ladderOverride_ && covered && !recording_ && ladder::chooseMode(candidates, 0.0, modeLadder_.manualOrder) >= 0) {
            for (const ladder::Candidate &c : candidates)
                if (c.usable && c.cap > 0.0)
                    out.fpsMax = std::max(out.fpsMax, c.ceiling);
        }
        return;
    }
    const std::vector<size_t> order = ladder::useOrder(candidates, modeLadder_.manualOrder);
    double top = 0.0, runningCap = 0.0;
    for (size_t k = 0; k < order.size(); ++k) {
        const ladder::Candidate &c = candidates[order[k]];
        out.ladderTops.push_back(c.cap);
        if (c.usable && c.cap > 0.0)
            top = std::max(top, c.ceiling);
        if (!out.ladderRung && c.usable && candidateIsRunning(c, out)) {
            out.ladderRung = static_cast<uint32_t>(k + 1);
            out.fpsTakeMax = c.ceiling;
            runningCap = c.cap;
        }
    }
    out.fpsMax = top;
    std::ostringstream cap;
    cap << runningCap;
    out.ladderText = out.ladderRung ? base + " \u00b7 " + format + " \u00b7 up to " + cap.str() + " fps"
                                    : base + " \u00b7 " + format;
}

// The derived limit fields (never persisted): what the table says the running mode holds, for the take length the table names, at
// the storage and switches in use. Information only; nothing here changes a setting.
void CameraController::fillLimitFieldsLocked(CaptureSettings &out) const
{
    out.limitFps = 0.0;
    out.limitShortFps = 0.0;
    out.limitBasis = "sensor";
    out.limitBy = "sensor";
    out.limitWhy.clear();
    out.splitEffective = !out.photoModeEnabled && out.recordingFormat != RecordingFormat::Mlv && !isProcessedVideoFormat(out.recordingFormat) &&
        bufferbudget::framesPerFolderForTake(bufferbudget::splitModeRequest().load(std::memory_order_acquire),
                                             bufferbudget::framesPerFolderRequest().load(std::memory_order_acquire), true,
                                             ladderContext_.fatLike, out.fps, out.fpsSpeedRamp) > 0;
    if (out.photoModeEnabled || isProcessedVideoFormat(out.recordingFormat)) {
        out.limitWhy = "Limits are not measured for H.264, ProRes and stills.";
        return;
    }
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    const sustained::Context context = limitContextLocked(out);
    ladder::Rung rung;
    rung.width = out.resolution.width;
    rung.height = out.resolution.height;
    rung.bits = out.rawBitDepth;
    rung.clearHdr = out.clearHdr;
    const sustained::Mode mode = limitModeLocked(rung);
    const double ceiling = maximumFpsForSettings(out, family);
    const sustained::Cap cap = sustained::capFor(context, mode, ceiling, tableCompression(out));   // the running format's cell
    if (cap.row.found) {
        out.limitFps = cap.fps;
        out.limitShortFps = cap.row.fpsShort;
        out.limitBasis = sustained::labelName(cap.row.label);
    }
    out.limitBy = cap.by;
    out.limitWhy = sustained::whyText(context, mode, cap, ceiling);
    bool replaced = false;   // the ladder's sentence took the place of the mode's own (whyText)
    if (ladderActiveForLocked(out)) {   // Dynamic resolution chose this mode: say what held a better one back
        const std::vector<ladder::Candidate> candidates = candidatesLocked(modeLadder_, out);
        if (recording_ && cap.fps < out.fps - 0.0005) {   // a lever or the storage changed in this take, or the fps runs above the table
            const int pick = ladder::chooseMode(candidates, out.fps, modeLadder_.manualOrder);
            if (pick >= 0 && !candidateIsRunning(candidates[static_cast<size_t>(pick)], out)) {
                const ladder::Candidate &next = candidates[static_cast<size_t>(pick)];
                out.limitWhy = "The limits changed: the camera switches to " + sustained::modeName(limitModeLocked(next.mode)) +
                               (next.format != formatWordOf(out)
                                    ? " in " + ladder::formatLabel(next.format) : std::string()) + " after this take.";
                return;
            }
        }
        const ladder::Candidate *best = nullptr;   // the mode ranked before this one that came closest
        double top = 0.0;
        bool ranked = false;
        for (const size_t k : ladder::useOrder(candidates, modeLadder_.manualOrder)) {
            const ladder::Candidate &c = candidates[k];
            if (!c.usable)
                continue;
            top = std::max(top, c.cap);
            if (!ranked && candidateIsRunning(c, out))
                ranked = true;
            else if (!ranked && (!best || c.cap > best->cap))
                best = &c;
        }
        if (ranked && cap.fps >= top - 0.0005 && out.fps >= cap.fps - 0.0005) {
            out.limitWhy = sustained::highestText(context, cap.fps, mode);
            replaced = true;
        } else if (ranked && best && best->cap < out.fps - 0.0005 && best->mode.upTo > 0.0) {
            // The better step stopped at the operator's own Up to, not at the table.
            out.limitWhy = "At " + sustained::wholeFps(out.fps) + " fps the camera records " + sustained::modeName(mode) + ": " +
                           sustained::modeName(limitModeLocked(best->mode)) + " is set to run up to " + sustained::wholeFps(best->cap) + " fps.";
            replaced = true;
        } else if (ranked && best && best->cap < out.fps - 0.0005) {
            ladder::Ladder single;
            single.rungs.push_back(best->mode);
            const sustained::Mode bestMode = limitModeLocked(best->mode);
            const std::string bestCompression = ladder::effectiveCompression(best->mode);
            const sustained::Cap bestCap = sustained::capFor(context, bestMode, ladderStatesLocked(single, out).front().modeCeiling,
                                                             bestCompression.c_str());
            out.limitWhy = sustained::steppedDownText(context, out.fps, mode, bestMode, bestCap);
            replaced = true;
        }
    }
    if (cap.row.found && cap.fps > 0.0 && out.fps > cap.fps + 0.0005)   // information, not a limit: the fps is the operator's
        out.limitWhy += sustained::aboveMeasuredText(out.fps, cap.fps);
    else if (replaced && cap.row.found && cap.fps <= 0.0 && cap.by != std::string("TDN"))   // a step's Up to runs a mode the table has at 0
        out.limitWhy += " " + sustained::modeName(mode) + (cap.row.cell && cap.row.cell->log ? " + Log" : "") +
                        " drops frames at every fps tried (" + sustained::labelName(cap.row.label) + "): dropped frames are likely.";
    if (out.dynresTdnRestore && ladderActiveForLocked(out))
        out.limitWhy += " Dynamic resolution turned preview temporal denoise off for this mode; it comes back on in an HD mode.";
    if (ladderOverride_ && modeLadder_.enabled)
        out.limitWhy += " Picked by hand: Dynamic resolution changes the mode at the next fps change.";
}

// The editor's extras for one mode: the sensor window the probe reports, the binning, and the FPS
// ceiling in each format (0 where the format cannot run the mode: Lossy DNG in Clear HDR, ProRes and H.264 in
// any mode but a 10-bit SDR one the format keeps).
void CameraController::fillRungExtrasLocked(ladder::RungState &state, const ladder::Rung &rung) const
{
    for (size_t i = 0; i < ladder::kFormatCount; ++i) {
        ladder::Ladder single;
        single.rungs.push_back(rung);
        single.rungs.back().formatSet = ladder::kFormatWords[i];   // this asks for each format in turn, whatever the operator set
        const bool lossy = i == 2 || i == 3;
        const ladder::RungState probe = (lossy && rung.clearHdr) ? ladder::RungState{} : ladderStatesLocked(single, settings_).front();
        state.ceilingBy[i] = probe.usable ? probe.modeCeiling : 0.0;
    }
    SensorMode mode;
    if (!probedModeLocked(rung, &mode))
        return;
    state.rawWidth = mode.size.width;
    state.rawHeight = mode.size.height;
    unsigned windowW = 0, windowH = 0;
    if (std::sscanf(mode.crop.c_str(), "(%*d, %*d)/%ux%u", &windowW, &windowH) == 2) {
        state.windowWidth = windowW;
        state.windowHeight = windowH;
    }
    state.binning = mode.binning;
}

bool CameraController::probedModeLocked(const ladder::Rung &rung, SensorMode *found) const
{
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    // The probe lists what the sensor delivers; a rung is the active picture (the IMX585 16-bit frame has
    // optical-black rows on top and bottom).
    Resolution wire{ rung.width, rung.height };
    if (family == SensorFamily::Imx585) {
        if (const auto transport = apertar::imx585::transportFor(
                apertar::imx585::classFor(rung.bits, rung.clearHdr), rung.width, rung.height, 0))
            wire = Resolution{ transport->width, transport->height };
    }
    for (const SensorMode &mode : sensorModes()) {
        // IMX283: the probe lists transport sizes, the rung is the active picture
        const Resolution modeSize = family == SensorFamily::Imx283 ? imx283ActiveForTransport(mode.size, mode.bitDepth) : mode.size;
        if (modeSize.width != wire.width || modeSize.height != wire.height ||
            mode.clearHdr != rung.clearHdr || mode.bitDepth != rung.bits)
            continue;
        *found = mode;
        return true;
    }
    return false;
}

// The probe's modes in Core's identity (the IMX585 16-bit frame is the active picture plus optical-black rows; the
// mode is the picture), each once.
std::vector<ladder::Rung> CameraController::poolModesLocked() const
{
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    std::vector<ladder::Rung> pool;
    for (const SensorMode &mode : sensorModes()) {
        ladder::Rung rung;
        rung.width = mode.size.width;
        rung.height = mode.size.height;
        if (family == SensorFamily::Imx585) {
            const auto active = apertar::imx585::activeFor({ mode.size.width, mode.size.height }, mode.bitDepth);
            if (!active)
                continue;
            rung.width = active->width;
            rung.height = active->height;
        } else if (family == SensorFamily::Imx283) {
            const Resolution active = imx283ActiveForTransport(mode.size, mode.bitDepth);   // the probe lists transport sizes
            rung.width = active.width;
            rung.height = active.height;
        }
        rung.bits = mode.bitDepth;
        rung.clearHdr = mode.clearHdr;
        if (rung.clearHdr && family != SensorFamily::Imx585)
            continue;   // Clear HDR is an IMX585 feature
        bool known = false;
        for (const auto &entry : pool)
            known = known || ladder::sameMode(entry, rung);
        if (!known && (rung.bits == 10 || rung.bits == 12 || rung.bits == 16))
            pool.push_back(rung);
    }
    return pool;
}

// The levers that move the table's numbers, with the context change each one makes when it is flipped. The camera owns
// TDN and phase lock; the application pushes aids and the split (setLadderContext). Existing commands only: a set_on or
// set_off with several commands is an array to send in order.
std::vector<std::pair<ladder::Lever, std::function<void(sustained::Context &)>>> CameraController::ladderLeversLocked() const
{
    std::vector<std::pair<ladder::Lever, std::function<void(sustained::Context &)>>> out;
    {
        ladder::Lever v;
        v.name = "tdn_off_in_4k";
        v.label = "Preview denoise off in 4K";
        v.on = modeLadder_.tdnOff;
        v.optimal = true;
        v.setOn = "{\"cmd\":\"set_mode_ladder\",\"tdn\":\"off_in_4k\"}";
        v.setOff = "{\"cmd\":\"set_mode_ladder\",\"tdn\":\"keep\"}";
        v.effect = "Preview temporal denoise on drops frames at every rate in an unbinned mode (4K and crops). With this on, "
                   "Dynamic resolution turns it off for those modes and back on in HD. "
                   "Off: Dynamic resolution leaves denoise as set. With denoise on, 4K modes are skipped.";
        v.basis = "measured";
        const bool tdnOff = modeLadder_.tdnOff;
        const bool tdn = settings_.previewTdn, restore = settings_.dynresTdnRestore, recording = recording_;
        out.push_back({ v, [=](sustained::Context &ctx) { ctx.tdn = tdnOff ? (tdn || restore) : (tdn && recording); } });
    }
    {
        ladder::Lever v;
        v.name = "phase_lock";
        v.label = "Frame-rate phase lock";
        v.on = settings_.fpsPhaseLock;
        v.optimal = false;
        v.setOn = "{\"cmd\":\"set_fps_phase_lock\",\"enabled\":\"true\"}";
        v.setOff = "{\"cmd\":\"set_fps_phase_lock\",\"enabled\":\"false\"}";
        v.effect = "Phase lock costs a back-end mode (4K Clear HDR, 4K uncompressed) 1 fps.";
        v.basis = "derived";
        out.push_back({ v, [](sustained::Context &ctx) { ctx.lock = !ctx.lock; } });
    }
    {
        ladder::Lever v;
        v.name = "aids";
        v.label = "Focus peaking and zebra";
        v.on = ladderContext_.aidsOn;
        v.optimal = true;
        v.setOn = "{\"cmd\":\"set_focus_peaking_enabled\",\"enabled\":\"true\"}";
        v.setOff = "[{\"cmd\":\"set_focus_peaking_enabled\",\"enabled\":\"false\"},{\"cmd\":\"set_zebra_enabled\",\"enabled\":\"false\"}]";
        v.effect = "With peaking and zebra both off a back-end mode drops frames sooner (about 1 fps); the cause is unconfirmed.";
        v.basis = "derived";
        out.push_back({ v, [](sustained::Context &ctx) { ctx.aidsOn = !ctx.aidsOn; } });
    }
    if (ladderContext_.fatLike) {
        ladder::Lever v;
        v.name = "split";
        v.label = "Split long takes";
        v.on = ladderContext_.splitOn;
        v.optimal = true;
        v.setOn = "{\"cmd\":\"set_frames_per_folder\",\"mode\":\"auto\"}";
        v.setOff = "{\"cmd\":\"set_frames_per_folder\",\"mode\":\"off\"}";
        v.effect = "On exFAT and FAT one folder for the whole take slows file creation: with the split off, takes over " +
                   std::to_string(sustained::kTargetMinutes) + " minutes slow down above " + sustained::wholeFps(sustained::flatFolderMaxFps()) +
                   " fps.";
        v.basis = "derived";
        out.push_back({ v, [](sustained::Context &ctx) { ctx.splitOn = !ctx.splitOn; } });
    }
    return out;
}

std::string CameraController::modeLadderJsonLocked(const ladder::Ladder &draft, const std::vector<std::string> &errors,
                                                   const std::vector<std::string> &warnings) const
{
    const auto levers = ladderLeversLocked();
    // The enabled modes in the order Dynamic resolution tries them (the table's, or the saved one), with the step each serves.
    const std::vector<ladder::Candidate> candidates = candidatesLocked(draft, settings_);
    const sustained::Context context = limitContextLocked(settings_);
    ladder::Ladder shown = draft;
    shown.rungs.clear();
    std::vector<ladder::RungState> states;
    std::vector<ladder::StepInfo> info;
    std::vector<std::string> allWarnings = warnings;
    double reached = 0.0;                 // the highest cap of the steps before this one
    sustained::Mode reachedMode;
    sustained::Cap reachedCap;
    int running = -1;
    for (const size_t index : ladder::useOrder(candidates, draft.manualOrder)) {
        const ladder::Candidate &c = candidates[index];
        ladder::Ladder single;
        single.rungs.push_back(c.mode);
        ladder::RungState state = ladderStatesLocked(single, settings_).front();
        const sustained::Mode limitMode = limitModeLocked(c.mode);
        const RecordingFormat stepKind = recordingFormatOfWord(c.format);
        const sustained::Context stepContext = stepContextLocked(context, c.mode, stepKind);   // the step's own Log
        const bool useTable = tableCoversFormat(c.format);   // ProRes and H.264: no rows, the sensor's ceiling in that format
        const char *tableWord = c.format == "mlv" ? nullptr : c.format.c_str();
        sustained::Cap cap;
        if (useTable) {
            cap = sustained::capFor(stepContext, limitMode, state.modeCeiling, tableWord);
        } else {
            cap.fps = sustained::stepDown(state.modeCeiling);
            cap.limit = state.modeCeiling;
        }
        ladder::StepInfo step;
        step.format = c.format;
        step.fps30 = cap.row.found ? cap.row.fps30 : 0.0;
        step.minutes = cap.row.found ? cap.row.minutes : 30;
        step.fpsShort = cap.row.found ? cap.row.fpsShort : 0.0;
        step.basis = cap.row.found ? sustained::labelName(cap.row.label) : "sensor";
        step.wall = cap.by;
        step.upToSuggested = c.usable ? cap.fps : 0.0;
        ladder::Rung table = c.mode;   // the table cell's compression, whatever the operator set
        table.formatSet.clear();
        step.compressionSuggested = ladder::effectiveCompression(table);
        step.logAvailable = cdngLogAvailable(stepKind);
        step.logEffective = stepContext.log && step.logAvailable;
        const bool runningStep = c.usable && candidateIsRunning(c, settings_);
        step.overMeasured = runningStep && cap.row.found && settings_.fps > step.upToSuggested + 0.0005;   // running above the table's step
        if (c.usable && useTable) {   // what the step's suggested cap would be with only one lever flipped
            for (const auto &[lever, flip] : levers) {
                sustained::Context flipped = context;
                flip(flipped);
                const double with = sustained::capFor(stepContextLocked(flipped, c.mode, stepKind), limitMode, state.modeCeiling,
                                                      tableWord).fps;
                if (std::abs(with - cap.fps) > 0.0005)
                    step.leverCaps.emplace_back(lever.name, with);
            }
        }
        step.neverUsed = !c.usable || c.cap <= 0.0 || c.cap <= reached + 0.0005;
        step.why = !c.usable ? sustained::modeName(limitMode) + " is skipped in " + ladder::formatLabel(c.format) + "."
            : useTable ? sustained::whyText(stepContext, limitMode, cap, state.modeCeiling)
                    : "The limits table has no measurement for " + ladder::formatLabel(c.format) + ": the sensor's own limit of " +
                          sustained::wholeFps(state.modeCeiling) + " fps in " + sustained::modeName(limitMode) + " applies.";
        sustained::Cap held = reachedCap;   // what the earlier step really serves: its UPTO may differ from the table
        held.fps = reached;
        if (c.usable && c.cap > 0.0 && step.neverUsed) {
            step.why += sustained::neverUsedText(reachedMode, held);
            if (draft.manualOrder)
                allWarnings.push_back(ladder::label(c.mode) + " is skipped." + sustained::neverUsedText(reachedMode, held));
        }
        if (!step.neverUsed) {
            reached = c.cap;
            reachedMode = limitMode;
            reachedCap = cap;
        }
        info.push_back(step);
        state.modeCeiling = c.cap;
        state.usable = c.usable && c.cap > 0.0;
        fillRungExtrasLocked(state, c.mode);
        if (running < 0 && state.usable && candidateIsRunning(c, settings_))
            running = static_cast<int>(states.size());
        shown.rungs.push_back(c.mode);
        states.push_back(state);
    }
    std::vector<ladder::PoolEntry> pool;
    for (const ladder::Rung &rung : poolModesLocked()) {
        ladder::Ladder single;
        single.rungs.push_back(rung);
        ladder::RungState poolState = ladderStatesLocked(single, settings_).front();
        fillRungExtrasLocked(poolState, rung);
        ladder::PoolEntry entry;
        entry.mode = rung;
        entry.state = poolState;
        if (poolState.usable && context.board == sustained::Board::Pi5) {   // the table's estimate on this storage
            const std::string word = stepFormatWord(settings_, rung);
            const sustained::Cap cap = sustained::capFor(stepContextLocked(context, rung, recordingFormatOfWord(word)), limitModeLocked(rung),
                                                         poolState.modeCeiling, word == "mlv" ? nullptr : word.c_str());
            if (tableCoversFormat(word) && cap.row.found) {
                entry.storageFps = cap.fps;
                entry.storageMinutes = cap.row.minutes;
                entry.storageBasis = sustained::labelName(cap.row.label);
                entry.storage = context.storage == sustained::Kind::Nvme ? "nvme" : "ssd";
            }
        }
        pool.push_back(entry);
    }
    std::vector<ladder::Lever> leverList;
    for (const auto &entry : levers)
        leverList.push_back(entry.first);
    // The modes Dynamic resolution may use on this sensor in every frame shape (the steps above are the running
    // shape's): the card's Activated sensor modes marks these Active.
    std::vector<std::string> activated;
    for (const ladder::Rung &rung : enabledModesLocked(draft)) {
        const std::string key = ladder::modeKey(rung);
        if (std::find(activated.begin(), activated.end(), key) == activated.end())
            activated.push_back(key);
    }
    return ladder::toJson(shown, states, running, info, pool, errors, allWarnings, leverList, sustained::kTargetMinutes,
                          recordFormatName(settings_), recordFormatLabel(settings_), activated);
}

std::string CameraController::modeLadderJson() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> errors, warnings;
    ladder::validateModes(modeLadder_, ladderStatesLocked(modeLadder_, settings_), errors, warnings, modeLadder_.rungs);
    return modeLadderJsonLocked(modeLadder_, errors, warnings);
}

void CameraController::setLadderContext(const sustained::Context &context)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // A fuller card alone is not news: an event goes out when a fact changes or the card crosses 94 percent.
    sustained::Context before = ladderContext_, after = context;
    const bool crossed = sustained::cardNearlyFull(before) != sustained::cardNearlyFull(after);
    before.fillFraction = after.fillFraction = 0.0;
    const bool changed = !(before == after);
    ladderContext_ = context;
    if (changed && ladderReapplyLocked())
        return;   // the apply sent the settings event
    if (crossed || changed)
        emitSettingsEventLocked();
}

bool CameraController::setModeLadder(const std::optional<std::string> &rungs, std::optional<bool> enabled,
                                     const std::optional<std::string> &enableMode, const std::optional<std::string> &disableMode,
                                     const std::optional<std::string> &aspects, const std::optional<std::string> &tdn,
                                     const std::optional<std::string> &order, bool dryRun, std::string *json, std::string *error)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (tdn && *tdn != "keep" && *tdn != "off_in_4k") {
        *error = "The TDN option must be keep or off_in_4k.";
        return false;
    }
    if (order && *order != "auto" && *order != "manual") {
        *error = "The order must be auto or manual.";
        return false;
    }
    std::vector<std::string> aspectList;
    if (aspects) {
        std::string parseError;
        if (!ladder::parseAspects(*aspects, aspectList, parseError)) {
            *error = parseError;
            return false;
        }
    }
    // The aspect filter alone changes only what the WebUI lists, never the mode: no take refusal, no check
    // that could refuse it, no apply, no settings event. The reply shows the errors as get_mode_ladder does.
    if (aspects && !rungs && !enabled && !enableMode && !disableMode && !tdn && !order) {
        ladder::Ladder shown = modeLadder_;
        shown.aspects = aspectList;
        if (!dryRun && aspectList != modeLadder_.aspects) {
            modeLadder_.aspects = aspectList;
            settings_.dynresAspects = ladder::aspectsText(aspectList);
            persistSettingsLocked();
        }
        std::vector<std::string> shownErrors, shownWarnings;
        ladder::validateModes(shown, ladderStatesLocked(shown, settings_), shownErrors, shownWarnings, modeLadder_.rungs);
        *json = modeLadderJsonLocked(shown, shownErrors, shownWarnings);
        return true;
    }
    if (recording_ && !dryRun) {
        *error = "Stop recording before changing Dynamic resolution.";
        return false;
    }
    ladder::Ladder draft = modeLadder_;   // keeps the aspect filter unless aspects is given
    bool listGiven = false;
    const auto parseList = [&](const std::string &text, std::vector<ladder::Rung> &out) {
        std::string parseError;
        if (!ladder::parseModes(text, out, parseError)) {
            *error = parseError;
            return false;
        }
        followDriverCropSizes(out);
        return true;
    };
    std::vector<ladder::Rung> carried = modeLadder_.rungs;   // saved rungs kept as they are: not checked against this sensor
    if (rungs) {
        if (!parseList(*rungs, draft.rungs))
            return false;
        carried.clear();
        // The WebUI sends the steps it shows: this sensor's modes of the running frame shape (candidatesLocked).
        // Saved modes of another shape or another sensor are not in that list; they stay as saved, after it, so a
        // reorder or a menu edit in 16:9 does not drop the 4:3 modes.
        const double aspect = settings_.resolution.height
            ? double(settings_.resolution.width) / settings_.resolution.height : 0.0;
        const std::vector<ladder::RungState> savedStates = ladderStatesLocked(modeLadder_, settings_);
        for (size_t i = 0; i < modeLadder_.rungs.size(); ++i) {
            const ladder::Rung &saved = modeLadder_.rungs[i];
            const bool sent = std::any_of(draft.rungs.begin(), draft.rungs.end(),
                                          [&saved](const ladder::Rung &r) { return ladder::sameStep(r, saved); });
            const bool shown = aspect > 0.0 && saved.height > 0 && i < savedStates.size() && savedStates[i].valid &&
                std::abs(double(saved.width) / saved.height / aspect - 1.0) <= 0.02;
            if (!sent && !shown) {
                draft.rungs.push_back(saved);
                carried.push_back(saved);
            }
        }
        listGiven = true;
    }
    // One mode in or out of the enabled list, at any time outside a take: no order, no threshold, nothing else to
    // check. An empty list stands for the default list, so the first edit starts from it.
    if (enableMode || disableMode) {
        std::vector<ladder::Rung> edit;
        if (!parseList(enableMode ? *enableMode : *disableMode, edit))
            return false;
        // The saved list is edited as saved: rungs of another sensor stay in it. When no saved rung is a mode of
        // this sensor, the default list becomes explicit beside them.
        std::vector<ladder::Rung> list = draft.rungs;
        if (ladder::nativeRungs(draft, ladderStatesLocked(draft, settings_)).empty())
            for (const ladder::Rung &rung : enabledModesLocked(draft))
                list.push_back(rung);
        ladder::applyEdit(list, edit, enableMode.has_value());
        ladder::Ladder edited = draft;
        edited.rungs = list;
        if (disableMode && ladder::nativeRungs(edited, ladderStatesLocked(edited, settings_)).empty()) {
            *error = "Enable at least one resolution.";
            return false;
        }
        draft.rungs = list;
        listGiven = true;
    }
    if (enabled)
        draft.enabled = *enabled;
    if (tdn)
        draft.tdnOff = *tdn == "off_in_4k";
    if (aspects)
        draft.aspects = aspectList;
    if (order) {
        draft.manualOrder = *order == "manual";
        // A saved order needs a saved list: the default list becomes explicit beside any other sensor's modes.
        if (draft.manualOrder && ladder::nativeRungs(draft, ladderStatesLocked(draft, settings_)).empty()) {
            for (const ladder::Rung &rung : enabledModesLocked(draft))
                draft.rungs.push_back(rung);
            listGiven = true;
        }
    }
    std::vector<std::string> errors, warnings;
    // A mode sent in the list that this sensor lacks is an error. Saved rungs carried along (another frame shape or
    // another sensor, kept after the sent list; or the whole saved list when none was sent) are not: only a sent or
    // newly enabled mode can be an error.
    ladder::validateModes(draft, ladderStatesLocked(draft, settings_), errors, warnings, carried);
    if (dryRun) {
        *json = modeLadderJsonLocked(draft, errors, warnings);
        return true;
    }
    if (!errors.empty()) {
        *error = errors.front();
        return false;
    }

    const ladder::Ladder previous = modeLadder_;
    const bool previousOverride = ladderOverride_;
    modeLadder_ = draft;
    ladderOverride_ = false;      // a changed ladder ends a Clear HDR override
    ladderPicks_.clear();         // and the hand picks made over the old ladder
    const auto store = [&](CaptureSettings &target) {
        target.dynresEnabled = draft.enabled;
        target.dynresTdnOff = draft.tdnOff;
        if (!draft.tdnOff)
            target.dynresTdnRestore = false;   // keep never touches TDN, so nothing is left to restore
        if (listGiven)
            target.dynresModes = ladder::modesText(draft.rungs);
        target.dynresAspects = ladder::aspectsText(draft.aspects);
        target.dynresOrder = draft.manualOrder ? "manual" : "auto";
    };
    // Switching the ladder on (or changing it) may put the camera in another rung: one apply.
    CaptureSettings next = settings_;
    store(next);
    const bool modeChanged = ladderRewriteLocked(next);
    // With the ladder idle (switched off, or no step can run) the camera records in the Record format, not in a step's.
    if (!modeChanged && next.recordChoice && !ladderActiveForLocked(next))
        next = inRecordFormat(next);
    const bool formatChanged = next.recordingFormat != settings_.recordingFormat ||
        next.cdngCompression != settings_.cdngCompression || next.lossyDngRatio != settings_.lossyDngRatio ||
        next.proresProfile != settings_.proresProfile;
    if (modeChanged || formatChanged) {
        if (!applySettingsLocked(next, modeRestartNeeded(next, settings_))) {
            modeLadder_ = previous;
            ladderOverride_ = previousOverride;
            *error = lastError_;
            return false;
        }
    } else {
        store(settings_);
        persistSettingsLocked();
        emitSettingsEventLocked();
    }
    std::vector<std::string> shownErrors, shownWarnings;
    ladder::validateModes(modeLadder_, ladderStatesLocked(modeLadder_, settings_), shownErrors, shownWarnings, modeLadder_.rungs);
    *json = modeLadderJsonLocked(modeLadder_, shownErrors, shownWarnings);
    return true;
}

bool CameraController::applyLadderToPreset(CaptureSettings &settings, bool namesMode, std::string *error) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ladderActiveForLocked(settings))
        return true;
    CaptureSettings wanted = settings;
    ladderRewriteLocked(wanted);
    if (!namesMode) {
        settings = wanted;
        return true;
    }
    const auto text = [](const CaptureSettings &s) {
        return ladder::label(ladder::modeRung(s.resolution.width, s.resolution.height, s.rawBitDepth, s.clearHdr));
    };
    if (wanted.resolution.width == settings.resolution.width && wanted.resolution.height == settings.resolution.height &&
        wanted.rawBitDepth == settings.rawBitDepth && wanted.clearHdr == settings.clearHdr) {
        settings.recordingFormat = wanted.recordingFormat;   // the ladder sets the step's format
        settings.cdngCompression = wanted.cdngCompression;
        settings.lossyDngRatio = wanted.lossyDngRatio;
        settings.proresProfile = wanted.proresProfile;
        settings.recordChoice = wanted.recordChoice;
        return true;
    }
    *error = "This preset records " + text(settings) + " at " + std::to_string(static_cast<int>(settings.fps)) +
             " fps; Dynamic resolution runs that rate in " + text(wanted) +
             ". Turn Dynamic resolution off to load it, or save the preset again.";
    return false;
}

bool CameraController::setIso(uint32_t iso)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (iso < 50 || iso > 51200) {
        setErrorLocked("ISO must be between 50 and 51200.");
        return false;
    }

    CaptureSettings next = settings_;
    next.iso = iso;
    next.isoAuto = false;
    next.isoAutoAfterClearHdr = false; // the operator's ISO stays, also after Clear HDR
    return applySettingsLocked(next, false);
}

bool CameraController::setIsoAuto(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled) {
        // Lock: auto off at the gain it is using now, so the picture does not jump.
        if (!settings_.isoAuto) {
            lastError_.clear();
            emitSettingsEventLocked();
            return true;
        }
        const float gain = (!simulateCamera_ && session_) ? session_->measuredAnalogueGain() : 0.0f;
        if (!std::isfinite(gain) || gain <= 0.0f) {
            setErrorLocked("Auto ISO has no measured gain yet; try again in a moment.");
            return false;
        }
        CaptureSettings next = settings_;
        next.iso = isoForMeasuredGain(gain);
        next.isoAuto = false;
        next.isoAutoAfterClearHdr = false;
        return applySettingsLocked(next, false);
    }
    if (settings_.clearHdr) {
        setErrorLocked("Auto ISO is off in Clear HDR: ISO holds its value and auto comes back in SDR.");
        return false;
    }
    CaptureSettings next = settings_;
    next.isoAuto = true;
    return applySettingsLocked(next, false);
}

bool CameraController::setShutterUs(uint32_t shutterUs)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (shutterUs == 0 || shutterUs > 30'000'000) {
        setErrorLocked("Shutter time must be greater than zero and at most 30 seconds.");
        return false;
    }
    if (settings_.photoModeEnabled && settings_.timelapseExposureLimitUs &&
        shutterUs > settings_.timelapseExposureLimitUs) {
        setErrorLocked("Shutter time stays within the timelapse interval.");
        return false;
    }
    const uint32_t ordinaryMaximum = uint32_t(std::ceil(1'000'000 / (settings_.photoModeEnabled ? std::min(24.0, settings_.fps) : settings_.fps)));
    if (shutterUs > ordinaryMaximum &&
        !(settings_.photoModeEnabled && settings_.longExposureEnabled)) {
        setErrorLocked("Enable Long Exposure in Still Mode for shutter times longer than a frame.");
        return false;
    }
    if (settings_.photoModeEnabled && settings_.longExposureEnabled && !simulateCamera_ && session_ &&
        shutterUs > session_->maximumStillExposureUs()) {
        setErrorLocked("This sensor mode supports at most " +
                       std::to_string(session_->maximumStillExposureUs() / 1000000.0) + " seconds exposure.");
        return false;
    }

    rampNominalShutterUs_ = 0; // an explicit shutter is the new nominal
    CaptureSettings next = settings_;
    next.shutterUs = shutterUs;
    next.shutterAuto = false;
    return applySettingsLocked(next, false);
}

bool CameraController::setShutterAuto()
{
    std::lock_guard<std::mutex> lock(mutex_);
    rampNominalShutterUs_ = 0;
    CaptureSettings next = settings_;
    next.shutterAuto = true;
    return applySettingsLocked(next, false);
}

bool CameraController::setExposureCompensation(double ev)
{
    std::lock_guard lock(mutex_);
    if (!std::isfinite(ev) || ev < -3.0 || ev > 3.0) {
        setErrorLocked("Exposure compensation must be between -3 and +3 EV.");
        return false;
    }
    if (!simulateCamera_ && session_ && !session_->exposureCompensationAvailable()) {
        setErrorLocked("Exposure compensation is unavailable for this camera pipeline.");
        return false;
    }
    CaptureSettings next = settings_;
    next.exposureCompensation = std::round(ev * 3.0) / 3.0;
    return applySettingsLocked(next, false);
}

bool CameraController::setExposureMetering(const std::string &value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto mode = normalizeExposureMetering(value);
    if (mode.empty() || !(settings_.exposureMeteringModes & exposureMeteringBit(mode))) {
        setErrorLocked("This metering mode is not supported by the active tuning/pipeline.");
        return false;
    }
    CaptureSettings next = settings_;
    next.exposureMetering = mode;
    return applySettingsLocked(next, false);
}

bool CameraController::setStillExposureMode(bool photoMode, bool longExposure, double intervalSeconds)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_ || timelapseActive()) {
        setErrorLocked("Stop recording or timelapse before changing still exposure mode.");
        return false;
    }
    CaptureSettings next = settings_;
    next.photoModeEnabled = photoMode;
    if (photoMode != settings_.photoModeEnabled) {
        restoreModeGeometryLocked(next);
        if (!photoMode)
            ladderRewriteLocked(next);      // T34: back from stills into the rung of the FPS
    }
    next.longExposureEnabled = longExposure;
    next.timelapseExposureLimitUs = photoMode ? timelapseExposureLimitUs(intervalSeconds) : 0;
    next = clampCaptureSettings(next);
    if (next.photoModeEnabled == settings_.photoModeEnabled &&
        next.longExposureEnabled == settings_.longExposureEnabled && next.shutterUs == settings_.shutterUs) {
        settings_.timelapseExposureLimitUs = next.timelapseExposureLimitUs;
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }
    return applySettingsLocked(next, photoMode != settings_.photoModeEnabled);
}

bool CameraController::setWhiteBalanceKelvin(uint32_t kelvin)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!settings_.whiteBalanceAvailable) {
        setErrorLocked("White balance is unavailable: the active tuning has no calibrated AWB/CT curve.");
        return false;
    }
    if (kelvin < 1500 || kelvin > 12000) {
        setErrorLocked("White balance must be between 1500K and 12000K.");
        return false;
    }

    CaptureSettings next = settings_;
    next.whiteBalanceKelvin = kelvin;
    next.whiteBalanceAuto = false;
    next.whiteBalanceAutoAfterClearHdr = false; // the operator's WB stays, also after Clear HDR
    return applySettingsLocked(next, false);
}

bool CameraController::setWhiteBalanceAuto()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!settings_.whiteBalanceAvailable) {
        setErrorLocked("White balance is unavailable: the active tuning has no calibrated AWB/CT curve.");
        return false;
    }
    if (settings_.clearHdr) {
        setErrorLocked("Auto WB is off in Clear HDR: WB holds its value and auto comes back in SDR.");
        return false;
    }
    CaptureSettings next = settings_;
    next.whiteBalanceAuto = true;
    return applySettingsLocked(next, false);
}

bool CameraController::setRecordingFormat(RecordingFormat format)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // The Record format is the operator's; a Dynamic resolution step may be running another one (recordChoice). This
    // sets the Record format, from the settings in it.
    const CaptureSettings home = inRecordFormat(settings_);
    auto requested = home;
    requested.recordingFormat = format;
    if (const char *error = unsupportedRecordingSettings(requested)) {
        setErrorLocked(error);
        return false;
    }
    if (recording_) {
        setErrorLocked("Stop recording to change the recording format.");
        return false;
    }

    // T34: cDNG and lossy DNG differ only in compression, which the ladder owns while it is active.
    if (format != home.recordingFormat && settingsProfileFormat(format) == settingsProfileFormat(home.recordingFormat) &&
        !settings_.photoModeEnabled && ladderActiveForLocked(settings_)) {
        setErrorLocked(kLadderOwnsCompression);
        return false;
    }
    const bool fixedTenBitFormat = !settings_.photoModeEnabled && isFixedTenBitRecordingFormat(format);
    if (home.recordingFormat == format && (!fixedTenBitFormat || settings_.rawBitDepth == 10)) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    CaptureSettings next = home;
    const auto oldProfile = settingsProfileFormat(home.recordingFormat);
    const auto newProfile = settingsProfileFormat(format);
    if (!settings_.photoModeEnabled && oldProfile != newProfile) {
        const auto saved = formatSettings_.find(newProfile);
        if (saved != formatSettings_.end()) {
            const std::string tuningFile = next.tuningFile;
            const TimecodeMode timecodeMode = next.timecodeMode;
            const std::string metering = next.exposureMetering;
            // Speed ramping and the phase lock are one switch for the camera, not one per
            // format: on in H.264 (where ramping waits) must mean on in cDNG and MLV too.
            const bool fpsSpeedRamp = next.fpsSpeedRamp;
            const bool fpsPhaseLock = next.fpsPhaseLock;
            const bool previewTdn = next.previewTdn;   // likewise one switch for the camera
            const bool mediaTrimEnabled = next.mediaTrimEnabled;   // one switch for the camera, not one per format
            const bool stopOnDroppedFrame = next.stopOnDroppedFrame;   // and so is this one
            const CdngLog cdngLog = next.cdngLog; // CineMate Log is one switch for the camera too
            const bool fpsSpeedRampKeepExposure = next.fpsSpeedRampKeepExposure;
            const bool fpsSpeedRampStretchAudio = next.fpsSpeedRampStretchAudio;
            const bool fpsSpeedRampReturn = next.fpsSpeedRampReturn;
            const double conformFps = next.conformFps;
            const std::string clipNameTemplate = next.clipNameTemplate;   // one naming scheme for the camera
            const bool dynresEnabled = next.dynresEnabled;   // one Dynamic resolution for the camera
            const std::string dynresModes = next.dynresModes;
            const std::string dynresAspects = next.dynresAspects;
            const std::string dynresOrder = next.dynresOrder;
            const bool dynresTdnOff = next.dynresTdnOff;
            const bool dynresTdnRestore = next.dynresTdnRestore;
            next = saved->second;
            next.tuningFile = tuningFile;
            next.timecodeMode = timecodeMode;
            next.exposureMetering = metering;
            next.fpsSpeedRamp = fpsSpeedRamp;
            next.fpsSpeedRampKeepExposure = fpsSpeedRampKeepExposure;
            next.fpsSpeedRampStretchAudio = fpsSpeedRampStretchAudio;
            next.fpsSpeedRampReturn = fpsSpeedRampReturn;
            next.conformFps = conformFps;
            next.clipNameTemplate = clipNameTemplate;
            next.fpsPhaseLock = fpsPhaseLock;
            next.previewTdn = previewTdn;
            next.mediaTrimEnabled = mediaTrimEnabled;
            next.stopOnDroppedFrame = stopOnDroppedFrame;
            next.cdngLog = cdngLog;
            next.dynresEnabled = dynresEnabled;
            next.dynresModes = dynresModes;
            next.dynresAspects = dynresAspects;
            next.dynresOrder = dynresOrder;
            next.dynresTdnOff = dynresTdnOff;
            next.dynresTdnRestore = dynresTdnRestore;
            if (format == RecordingFormat::Cdng)
                format = next.recordingFormat;
        }
    }
    next.recordingFormat = format;
    next.photoModeEnabled = settings_.photoModeEnabled;
    next.longExposureEnabled = settings_.longExposureEnabled;
    next.bracketingEnabled = settings_.bracketingEnabled;
    next.bracketingEv = settings_.bracketingEv;
    next.timelapseExposureLimitUs = settings_.timelapseExposureLimitUs;
    next = supportedRecordingSettings(next);
    if (fixedTenBitFormat)
        next.rawBitDepth = 10;
    ladderOverride_ = false;        // a new record format ends a Clear HDR override
    ladderPicks_.clear();
    ladderRewriteLocked(next);      // T34: the new format may serve another rung (a step may also name its own format)
    const bool currentUsesProcessedStream = !settings_.photoModeEnabled && isProcessedVideoFormat(settings_.recordingFormat);
    const bool nextUsesProcessedStream = !next.photoModeEnabled && isProcessedVideoFormat(next.recordingFormat);
    const bool requiresReconfigure = currentUsesProcessedStream || nextUsesProcessedStream ||
        next.resolution.width != settings_.resolution.width || next.resolution.height != settings_.resolution.height ||
        next.rawBitDepth != settings_.rawBitDepth;
    return applySettingsLocked(next, requiresReconfigure);
}

bool CameraController::setCdngCompression(CdngCompression compression)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change the compression.");
        return false;
    }
    if (recordIsRawDng(settings_) && ladderActiveForLocked(settings_)) {
        setErrorLocked(kLadderOwnsCompression);
        return false;
    }
    CaptureSettings next = settings_;
    next.cdngCompression = compression;
    return applySettingsLocked(next, false);
}

bool CameraController::setCdngLog(CdngLog log)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change Log.");
        return false;
    }
    switch (settings_.recordingFormat) {
    case RecordingFormat::H264:
        setErrorLocked("Log is not available in H.264.");
        return false;
    case RecordingFormat::Prores:
        setErrorLocked("Log is not available in ProRes.");
        return false;
    case RecordingFormat::Mlv:
        setErrorLocked("Log is not supported in MLV yet.");
        return false;
    case RecordingFormat::Cdng:
    case RecordingFormat::LossyDng:
        break;
    }
    CaptureSettings next = settings_;
    next.cdngLog = log;
    const bool ladderChange = ladderRewriteLocked(next);   // Log shifts the table's numbers
    next.cdngLog = log;   // the operator's switch wins over a step's own Log until the next step is applied
    const bool ok = applySettingsLocked(next, ladderChange);
    emitLogAppliedIfChangedLocked();
    return ok;
}

bool CameraController::setLossyDngRatio(LossyDngRatio ratio)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recordingCapabilities().rawCompression) {
        setErrorLocked("Lossy cDNG recording requires Raspberry Pi 5-class hardware.");
        return false;
    }
    if (recording_) {
        setErrorLocked("Stop recording to change the lossy cDNG ratio.");
        return false;
    }
    if (recordIsRawDng(settings_) && ladderActiveForLocked(settings_)) {
        setErrorLocked(kLadderOwnsCompression);
        return false;
    }
    CaptureSettings next = settings_;
    next.lossyDngRatio = ratio;
    return applySettingsLocked(next, false);
}

bool CameraController::setProresProfile(ProresProfile profile)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recordingCapabilities().prores) {
        setErrorLocked("ProRes recording requires Raspberry Pi 5-class hardware.");
        return false;
    }
    if (recording_) { setErrorLocked("Stop recording to change the ProRes profile."); return false; }
    CaptureSettings next = settings_;
    next.proresProfile = profile;
    if (next.recordChoice)   // the Record format's profile is the operator's: a step's profile is not
        next.recordChoice->proresProfile = profile;
    return applySettingsLocked(next, false);
}

bool CameraController::setProresColorProfile(ProresColorProfile profile)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recordingCapabilities().prores) {
        setErrorLocked("ProRes recording requires Raspberry Pi 5-class hardware.");
        return false;
    }
    if (recording_ || timelapseActive()) {
        setErrorLocked("Stop recording/timelapse before changing ProRes colour.");
        return false;
    }
    if (settings_.proresColorProfile == profile) return true;
    CaptureSettings next = settings_;
    next.proresColorProfile = profile;
    return applySettingsLocked(next, !next.photoModeEnabled && next.recordingFormat == RecordingFormat::Prores);
}

bool CameraController::setCdngPreviewColorProfile(ProresColorProfile profile)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_ || timelapseActive()) {
        setErrorLocked("Stop recording/timelapse before changing the cDNG preview profile.");
        return false;
    }
    if (settings_.cdngPreviewColorProfile == profile) return true;
    CaptureSettings next = settings_;
    next.cdngPreviewColorProfile = profile;
    return applySettingsLocked(next, activeIspColorProfile(next) != activeIspColorProfile(settings_));
}

bool CameraController::setTuningFile(const std::string &path)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == CameraState::Standby) {
        setErrorLocked("Wake the camera before changing tuning files.");
        return false;
    }
    if (recording_) {
        setErrorLocked("Stop recording to change the tuning file.");
        return false;
    }
    if (timelapseActive() || (!simulateCamera_ && session_ && session_->hasPendingPhotoCaptures())) {
        setErrorLocked("Wait for still captures and timelapse to finish before changing tuning files.");
        return false;
    }

    const std::string normalized = normalizeTuningFilePath(path);
    std::string validationError;
    if (!validateTuningFilePath(normalized, &validationError)) {
        setErrorLocked(validationError);
        return false;
    }

    if (settings_.tuningFile == normalized) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    CaptureSettings next = settings_;
    next.tuningFile = normalized;
    // A new calibration must not retain a CCM locked from the previous tuning.

    if (simulateCamera_ || !session_) {
        settings_ = next;
        applyProcessTuningFile(settings_.tuningFile);
        constrainExposureMetering(settings_, normalized.empty() ? 7 : activeTuningExposureMeteringModes());
        persistSettingsLocked();
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    const CaptureSettings previous = settings_;
    applyProcessTuningFile(normalized);
    if (!session_->reconfigure(next, &lastError_)) {
        const std::string applyError = lastError_;
        applyProcessTuningFile(previous.tuningFile);

        std::string recoverError;
        if (session_->reconfigure(previous, &recoverError)) {
            settings_ = session_->currentSettings();
            state_ = CameraState::Ready;
            lastError_ = "Could not apply tuning file: " + applyError;
        } else {
            state_ = CameraState::Error;
            lastError_ = "Could not apply tuning file: " + applyError
                + "; recovery failed: " + recoverError;
        }
        emitSettingsEventLocked();
        return false;
    }

    settings_ = session_->currentSettings();
    persistSettingsLocked();
    lastError_.clear();
    emitSettingsEventLocked();
    return true;
}

bool CameraController::setRawBitDepth(uint32_t bitDepth)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change the raw bit depth.");
        return false;
    }
    const bool ladderWasActive = ladderActiveForLocked(settings_);   // a manual pick pins the mode (ladderOverride_)

    const SensorFamily sensorFamily = (!simulateCamera_ && session_)
        ? session_->sensorFamily()
        : SensorFamily::Unknown;
    const CaptureSettings home = inRecordFormat(settings_);   // a manual pick records in the Record format, not a step's
    if (!settings_.photoModeEnabled && isFixedTenBitRecordingFormat(home.recordingFormat)) {
        CaptureSettings next = home;
        next.rawBitDepth = 10;
        lastError_.clear();
        if (settings_.rawBitDepth == next.rawBitDepth) {
            emitSettingsEventLocked();
            return true;
        }
        return applySettingsLocked(next, true);   // 10-bit by rule: no choice to pin
    }

    CaptureSettings requested = home;
    requested.rawBitDepth = normalizeRawBitDepth(bitDepth);
    requested = sanitizeSettingsForSensor(requested, sensorFamily, (!simulateCamera_ && session_ && session_->monochromeSensor()));
    if (settings_.rawBitDepth == requested.rawBitDepth) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    CaptureSettings next = home;
    next.rawBitDepth = requested.rawBitDepth;
    const bool overrideBefore = ladderOverride_;
    ladderOverride_ = ladderWasActive || overrideBefore;   // pinned until the next fps change
    if (!applySettingsLocked(next, true)) {
        ladderOverride_ = overrideBefore;
        return false;
    }
    rememberLadderPickLocked();
    return true;
}

bool CameraController::setClearHdr(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change Clear HDR.");
        return false;
    }
    // An explicit choice beats Dynamic resolution: it pins the mode until the fps, the record format or the
    // enabled list changes, or the switch goes off (they end ladderOverride_).
    const bool ladderWasActive = ladderActiveForLocked(settings_);

    const SensorFamily sensorFamily = (!simulateCamera_ && session_)
        ? session_->sensorFamily()
        : SensorFamily::Unknown;
    CaptureSettings next = inRecordFormat(settings_);   // a manual pick records in the Record format, not a step's
    next.clearHdr = enabled;
    // Clear HDR is entered at 4K, as the UIs label it; set_resolution picks another Clear HDR row after.
    if (enabled && !settings_.clearHdr && sensorFamily == SensorFamily::Imx585)
        next.resolution = Resolution{ 3840, 2160 };
    applyClearHdrCompression(next, settings_.clearHdr);   // before the sanitiser: lossless limits only apply to lossless
    if (enabled && !settings_.clearHdr && !simulateCamera_ && session_) {
        // Auto ISO and WB stop in Clear HDR (the sanitiser turns them off); hold the values
        // they are using now rather than the last manual ones.
        if (settings_.isoAuto) {
            if (const float gain = session_->measuredAnalogueGain(); std::isfinite(gain) && gain > 0.0f)
                next.iso = isoForMeasuredGain(gain);
        }
        if (settings_.whiteBalanceAuto) {
            if (const WhiteBalanceMeasurement wb = session_->measuredWhiteBalance(); wb.valid() && wb.kelvin)
                next.whiteBalanceKelvin = std::clamp<uint32_t>(wb.kelvin, 1500, 12000);
        }
    }
    next = sanitizeSettingsForSensor(next, sensorFamily, (!simulateCamera_ && session_ && session_->monochromeSensor()));
    if (enabled && !next.clearHdr) {
        // The sanitiser clears it for sensors other than the IMX585.
        setErrorLocked("Clear HDR needs an IMX585.");
        return false;
    }
    if (settings_.clearHdr == next.clearHdr && settings_.rawBitDepth == next.rawBitDepth) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    const bool overrideBefore = ladderOverride_;
    if (ladderWasActive)
        ladderOverride_ = true;     // before the apply, so the state event it emits already says "overridden"
    if (!applySettingsLocked(next, true)) {
        ladderOverride_ = overrideBefore;
        return false;
    }
    rememberLadderPickLocked();
    return true;
}

namespace {

const char *hdrKnobRefusal(const CaptureSettings &settings, bool recording)
{
    if (recording)
        return "Stop recording to change Clear HDR settings.";
    if (!settings.clearHdr)
        return "Clear HDR settings require Clear HDR to be on.";
    return nullptr;
}

} // namespace

// Commits the knob change, then pushes it to the sensor. A failed sensor write keeps the stored value,
// which is re-applied at the next camera start.
bool CameraController::commitHdrKnobsLocked(const CaptureSettings &next)
{
    lastError_.clear();
    if (!applySettingsLocked(next, false))
        return false;
#if APERTARCORE_HAS_LIBCAMERA
    if (!simulateCamera_ && session_) {
        std::string error;
        if (!applyImx585HdrControls(settings_, &error)) {
            setErrorLocked(error);
            return false;
        }
    }
#endif
    return true;
}

bool CameraController::setHdrThresholdHigh(uint32_t value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (const char *refusal = hdrKnobRefusal(settings_, recording_)) {
        setErrorLocked(refusal);
        return false;
    }
    if (value > 4095) {
        setErrorLocked("HDR high threshold must be 0-4095.");
        return false;
    }
    if (value < settings_.hdrThresholdLow) {
        setErrorLocked("HDR high threshold must be at or above the low threshold.");
        return false;
    }
    CaptureSettings next = settings_;
    next.hdrThresholdHigh = value;
    return commitHdrKnobsLocked(next);
}

bool CameraController::setHdrThresholdLow(uint32_t value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (const char *refusal = hdrKnobRefusal(settings_, recording_)) {
        setErrorLocked(refusal);
        return false;
    }
    if (value > 4095) {
        setErrorLocked("HDR low threshold must be 0-4095.");
        return false;
    }
    if (value > settings_.hdrThresholdHigh) {
        setErrorLocked("HDR low threshold must be at or below the high threshold.");
        return false;
    }
    CaptureSettings next = settings_;
    next.hdrThresholdLow = value;
    return commitHdrKnobsLocked(next);
}

bool CameraController::setHdrBlend(uint32_t value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (const char *refusal = hdrKnobRefusal(settings_, recording_)) {
        setErrorLocked(refusal);
        return false;
    }
    if (value > 7) {
        setErrorLocked("HDR blend must be 0-7.");
        return false;
    }
    CaptureSettings next = settings_;
    next.hdrBlend = value;
    return commitHdrKnobsLocked(next);
}

bool CameraController::setHdrGainAdder(uint32_t value)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (const char *refusal = hdrKnobRefusal(settings_, recording_)) {
        setErrorLocked(refusal);
        return false;
    }
    if (value > 5) {
        setErrorLocked("HDR gain adder must be 0-5.");
        return false;
    }
    CaptureSettings next = settings_;
    next.hdrGainAdder = value;
    return commitHdrKnobsLocked(next);
}

bool CameraController::setH264Resolution(Resolution resolution)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change the H.264 resolution.");
        return false;
    }

    if (!isSupportedProcessedVideoResolution(settings_.recordingFormat, resolution)) {
        setErrorLocked("Unsupported H.264 recording resolution.");
        return false;
    }

    const Resolution normalized = normalizeProcessedVideoResolution(settings_.recordingFormat, resolution);
    if (settings_.h264Resolution.width == normalized.width &&
        settings_.h264Resolution.height == normalized.height) {
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }

    CaptureSettings next = settings_;
    next.h264Resolution = normalized;
    return applySettingsLocked(next, !settings_.photoModeEnabled && isProcessedVideoFormat(settings_.recordingFormat));
}

bool CameraController::setTimecodeMode(TimecodeMode mode)
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings next = settings_;
    next.timecodeMode = mode;
    return applySettingsLocked(next, false);
}

bool CameraController::setConformFps(double fps)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!std::isfinite(fps) || fps < 1.0 || fps > 120.0) {
        setErrorLocked("Conform FPS must be between 1 and 120.");
        return false;
    }
    CaptureSettings next = settings_;
    next.conformFps = fps;
    return applySettingsLocked(next, false);
}

std::string CameraController::clipNameSensorLocked() const
{
    if (simulateCamera_)
        return "Simulated";
    if (!session_)
        return "Unknown";
    return sensorFamilyName(session_->sensorFamily());
}

// No I/O here: it runs under mutex_ on every settings read and event, so it looks names up in the media
// watcher's last listing of the root, not on the medium.
void CameraController::fillClipNameExampleLocked(CaptureSettings &out) const
{
    // The example is the next take's name. During a take it keeps its last value: with a time token the numbering lists
    // the medium's root, and on exFAT a listing takes the lock every frame create needs.
    if (recording_ || prerollTake_)
        return;
    try {
        const std::vector<std::string> names(clipFolderNames_.begin(), clipFolderNames_.end());
        out.clipNameExample = nextClipFolderName([this](const std::string &name) {
            return clipFolderNames_.count(name) > 0;
        }, names, out, clipNameSensorLocked(), std::chrono::system_clock::now());
    } catch (const std::exception &) {
        out.clipNameExample.clear();
    }
}

void CameraController::setClipFolderNames(std::set<std::string> names)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_)
        return;   // listed before the take began: it lacks the take's folder (startRecording added it)
    clipFolderNames_ = std::move(names);
}

bool CameraController::setClipNameTemplate(const std::string &value, std::string *stored)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_ || prerollTake_) {
        setErrorLocked("Stop recording to change clip names.");
        return false;
    }
    const auto parsed = apertar::clipname::parse(value);
    if (!parsed.ok) {
        setErrorLocked(parsed.error);
        return false;
    }
    CaptureSettings next = settings_;
    next.clipNameTemplate = parsed.normalized;
    if (!applySettingsLocked(next, false))
        return false;
    if (stored)
        *stored = settings_.clipNameTemplate;
    return true;
}

bool CameraController::previewClipName(const std::string &value, std::string *example, std::string *error) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto parsed = apertar::clipname::parse(value.empty() ? settings_.clipNameTemplate : value);
    if (!parsed.ok) {
        if (error) *error = parsed.error;
        return false;
    }
    CaptureSettings probe = settings_;
    probe.clipNameTemplate = parsed.normalized;
    try {
        const std::string name = nextClipFolderName(mediaRootPath(mediaRoot_), probe, clipNameSensorLocked(),
                                                    std::chrono::system_clock::now());
        if (example) *example = name;
    } catch (const std::exception &e) {
        if (error) *error = e.what();
        return false;
    }
    return true;
}

apertar::clipname::TwoNames CameraController::twoCameraClipNames(const apertar::clipname::PartnerNaming &partner,
                                                                 int64_t wallMicros, const std::string &templateText) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::filesystem::path root = mediaRootPath(mediaRoot_);
    const std::chrono::system_clock::time_point at{std::chrono::duration_cast<std::chrono::system_clock::duration>(
        std::chrono::microseconds(wallMicros))};
    const apertar::clipname::Values own = clipNameValues(settings_, clipNameSensorLocked(), at);
    return apertar::clipname::nameTwoCameras(
        templateText.empty() ? settings_.clipNameTemplate : templateText, own, partner, wallMicros, settings_.fps,
        [&](const std::string &name) {
            std::error_code ec;
            return std::filesystem::exists(root / name, ec);
        },
        [&] {
            std::vector<std::string> names;
            std::error_code ec;
            for (const auto &entry : std::filesystem::directory_iterator(root, ec))
                names.push_back(entry.path().filename().string());
            return names;
        });
}

bool CameraController::setFpsPhaseLock(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings next = settings_;
    next.fpsPhaseLock = enabled;
    const bool ladderChange = ladderRewriteLocked(next);   // the lock shifts the table's numbers
    return applySettingsLocked(next, ladderChange);
}

bool CameraController::setMediaTrimEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings next = settings_;
    next.mediaTrimEnabled = enabled;
    return applySettingsLocked(next, false);
}

bool CameraController::setPreviewTdn(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == CameraState::Standby) {
        setErrorLocked("Wake the camera before changing the preview temporal denoise.");
        return false;
    }
    if (recording_) {
        setErrorLocked("Stop recording to change preview temporal denoise.");
        return false;
    }
    if (timelapseActive() || (!simulateCamera_ && session_ && session_->hasPendingPhotoCaptures())) {
        setErrorLocked("Wait for still captures and timelapse to finish before changing the preview temporal denoise.");
        return false;
    }
    if (settings_.previewTdn == enabled) {
        if (settings_.dynresTdnRestore) {   // the operator's own choice now: nothing left to restore
            settings_.dynresTdnRestore = false;
            persistSettingsLocked();
        }
        lastError_.clear();
        emitSettingsEventLocked();
        return true;
    }
    CaptureSettings next = settings_;
    next.previewTdn = enabled;
    next.dynresTdnRestore = false;   // the operator decided
    ladderRewriteLocked(next);   // TDN takes the unbinned modes out of the table; the apply below reconfigures
    if (enabled && !next.previewTdn) {   // the option keeps it off for the mode the table picks
        setErrorLocked("Dynamic resolution keeps preview temporal denoise off in 4K. Set its TDN option to keep to use both.");
        return false;
    }
    // The pipeline restarts on the other tuning file, the same way setTuningFile does it.
    return applySettingsLocked(next, true);
}

bool CameraController::setStopOnDroppedFrame(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_) {
        setErrorLocked("Stop recording to change Stop on Dropped Frame.");
        return false;
    }
    CaptureSettings next = settings_;
    next.stopOnDroppedFrame = enabled;
    return applySettingsLocked(next, false);
}

std::string CameraController::activeTuningFile() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (simulateCamera_ || !session_)
        return settings_.tuningFile;
    return session_->activeTuningFile();
}

bool CameraController::setFpsSpeedRamp(bool enabled, bool keepExposure, bool stretchAudio, bool returnAfter)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_ && enabled != settings_.fpsSpeedRamp) {
        // Frame numbering and the WAV endpoint follow this flag for the whole take.
        setErrorLocked("Stop recording before turning FPS ramping on or off.");
        return false;
    }
    if (enabled != settings_.fpsSpeedRamp || keepExposure != settings_.fpsSpeedRampKeepExposure)
        rampNominalShutterUs_ = 0;
    CaptureSettings next = settings_;
    next.fpsSpeedRamp = enabled;
    next.fpsSpeedRampKeepExposure = keepExposure;
    next.fpsSpeedRampStretchAudio = stretchAudio;
    next.fpsSpeedRampReturn = returnAfter;
    return applySettingsLocked(next, false);
}

bool CameraController::setAutofocusMode(AutofocusMode mode)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const bool startScan = mode == AutofocusMode::Auto && settings_.autofocusMode != AutofocusMode::Auto;
    CaptureSettings next = settings_;
    next.autofocusMode = mode;
    if (!applySettingsLocked(next, false))
        return false;
    // Choosing Auto scans once; the lens then holds until the next Focus once.
    if (startScan && !simulateCamera_ && session_) {
        std::string error;
        if (!session_->queueAutofocusOnce(&error))
            std::cerr << "ApertarCore autofocus: " << error << "\n";
    }
    return true;
}

// Focus once (the lens_autofocus action, set_lens autofocus=once): one libcamera autofocus scan, then the lens holds.
// The AF mode setting stays as it is; in Continuous, autofocus already follows the scene.
bool CameraController::autofocusOnce()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (settings_.autofocusMode == AutofocusMode::Continuous) {
        setErrorLocked("Autofocus is set to Continuous and follows the scene. Set it to Manual or Auto to focus once.");
        return false;
    }
    if (state_ == CameraState::Standby) {
        setErrorLocked("Wake the camera to focus.");
        return false;
    }
    if (simulateCamera_ || !session_) {
        setErrorLocked("Start the camera to focus.");
        return false;
    }
    std::string error;
    if (!session_->queueAutofocusOnce(&error)) {
        setErrorLocked(error);
        return false;
    }
    lastError_.clear();
    std::cerr << "ApertarCore autofocus: focus once\n";
    return true;
}

// Manual focus (set_lens focus, the focus pot and buttons) while the camera runs with libcamera's AF: true when the
// move went to libcamera as LensPosition. False (no session, standby, Continuous AF, or no AF in this tuning): the
// caller writes the lens board itself.
bool CameraController::setLensPosition(double inverseDistance)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (settings_.autofocusMode == AutofocusMode::Continuous || state_ == CameraState::Standby || simulateCamera_ ||
        !session_)
        return false;
    return session_->queueLensPosition(inverseDistance);
}

bool CameraController::setAutofocusRange(AutofocusRange range)
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings next = settings_;
    next.autofocusRange = range;
    return applySettingsLocked(next, false);
}

bool CameraController::setAutofocusSpeed(AutofocusSpeed speed)
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings next = settings_;
    next.autofocusSpeed = speed;
    return applySettingsLocked(next, false);
}

bool CameraController::setAutofocusWindow(double x, double y, double width, double height)
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings next = settings_;
    next.autofocusWindowX = x;
    next.autofocusWindowY = y;
    next.autofocusWindowWidth = width;
    next.autofocusWindowHeight = height;
    return applySettingsLocked(next, false);
}

bool CameraController::startRecording(const AudioRecordingOptions &audioOptions,
                                      const GyroRecordingOptions &gyroOptions,
                                      const TakeOptions &takeRequest)
{
    if (timelapseActive()) {
        std::lock_guard<std::mutex> lock(mutex_);
        setErrorLocked("Stop timelapse before recording.");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (prerollTake_) {
        setErrorLocked("Storage pre-roll is running. One moment.");
        return false;
    }
    if (state_ != CameraState::Ready) {
        setErrorLocked("Camera is not ready.");
        return false;
    }

    if (const char *error = unsupportedRecordingSettings(settings_)) {
        setErrorLocked(error);
        return false;
    }
    if (settings_.photoModeEnabled && settings_.longExposureEnabled &&
        settings_.shutterUs > uint32_t(std::ceil(1'000'000 / settings_.fps))) {
        setErrorLocked("Leave Still Mode before starting a long-exposure clip recording.");
        return false;
    }
    if (!simulateCamera_ && session_ && session_->hasPendingPhotoCaptures()) {
        setErrorLocked("Wait for the still capture to finish before recording.");
        return false;
    }
    TakeOptions take = takeRequest;
    take.info = &takeInfo_;
    if (simulateCamera_) {   // no session to name the folder: the take still tells get_state its name and slots
        takeInfo_.begin(take.clipName);
    }
    if (!simulateCamera_ && session_ && !session_->startRecording(mediaRoot_, settings_, audioOptions, gyroOptions, &lastError_, take)) {
        // Recording startup failures are usually media/audio setup problems, not
        // fatal camera-session failures. Keep the controller ready so the user
        // can retry without restarting the whole app.
        recording_ = false;
        state_ = CameraState::Ready;
        return false;
    }

    if (simulateCamera_) recordingDropWarning_.reset();
    if (!simulateCamera_) {
        // The take's folder exists now; the media watcher lists the root again only after the take.
        CaptureSettings take = settings_;
        fillClipNameExampleLocked(take);
        if (!take.clipNameExample.empty())
            clipFolderNames_.insert(take.clipNameExample);
    }
    recording_ = true;
    rampTakeBaseFps_ = settings_.fps;
    rampTakeChanged_ = false;
    recordingFailureReported_ = false;
    recordingFailureMessage_.clear();
    externalFailureMessage_.clear();
    externalMediumGone_ = false;
    recordingFaultName_.clear();
    state_ = CameraState::Recording;
    lastError_.clear();
    emitRecordingEventLocked();
    return true;
}

// ---- Storage pre-roll ----------------------------------------------------------------------------------------
// CineMate's storage warm-up: a short raw take at the sensor's maximum fps, written through the real path (the same
// camera session, DngRecordingQueue and write buffer), then deleted. It is not a take: recording_ stays false, the
// state stays Ready (so no "recording" event, no REC, no failure dialog, no tally), there is no audio and no gyro, and
// the queue's safety stop and the dropped-frames warning are off (prerollTake_). The fps is the sensor's maximum for
// the running mode (prerollMaximumFps: it overrides the lossless-JPEG cap, the mode ladder and the speed-ramp limits).
// It is applied directly (never through ladderRewriteLocked, so the ladder never switches resolution) and gets past the
// session's own sanitiser by session_->setPrerollFps, which also pins {period, period}, or {period, period + 1} with
// the phase lock on (fix A), FrameDurationLimits on every request. No reconfigure: the sensor mode is chosen by size
// and bit depth, not by fps. startStoragePreroll waits (at most 1 s) until a completed frame reports the new period,
// so the whole take runs at full speed. settings_ is changed without commit (not saved, no settings event) and
// restored from a copy in finishStoragePreroll. Both calls are made by Core's storage pre-roll thread only.
bool CameraController::startStoragePreroll(std::string *error, double *fpsOut)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto fail = [&](const std::string &message) {
        setErrorLocked(message);
        if (error) *error = message;
        return false;
    };
    if (simulateCamera_ || !session_)
        return fail("Storage pre-roll needs the camera.");
    if (prerollTake_)
        return fail("Storage pre-roll is already running.");
    if (recording_ || timelapseActive() || state_ != CameraState::Ready)
        return fail("Camera is not ready.");
    if (settings_.photoModeEnabled)
        return fail("Leave Still Mode before a storage pre-roll.");
    if (settings_.recordingFormat != RecordingFormat::Cdng && settings_.recordingFormat != RecordingFormat::LossyDng &&
        settings_.recordingFormat != RecordingFormat::Mlv)
        return fail("Storage pre-roll writes raw frames (cDNG, Lossy DNG or MLV).");
    if (const char *unsupported = unsupportedRecordingSettings(settings_))
        return fail(unsupported);
    if (session_->hasPendingPhotoCaptures())
        return fail("Wait for the still capture to finish first.");

    const SensorFamily family = session_->sensorFamily();
    const CaptureSettings saved = settings_;
    const CameraState stateBefore = state_;
    const double target = prerollMaximumFps(settings_, family);
    if (!(target > 0.0))
        return fail("No frame rate to pre-roll at.");

    // Every exit below undoes the override and the settings change.
    const auto undo = [&]() {
        session_->setPrerollFps(0.0);
        if (std::abs(saved.fps - settings_.fps) > 0.0001 || saved.shutterUs != settings_.shutterUs)
            applySettingsLocked(saved, false, /*commit=*/false);
        state_ = stateBefore;
    };

    session_->setPrerollFps(target);   // before the apply: the session sanitiser must not clamp it back
    {
        CaptureSettings next = settings_;
        if (!next.shutterAuto) {
            if (next.fpsSpeedRamp && next.fpsSpeedRampKeepExposure)
                next.shutterUs = std::min(next.shutterUs,
                                          static_cast<uint32_t>(std::max(1.0, std::floor(1000000.0 / target))));
            else
                next.shutterUs = shutterUsForPreservedAngle(next.shutterUs, next.fps, target);
        }
        next.fps = target;
        if (!applySettingsLocked(next, false, /*commit=*/false)) {
            const std::string message = lastError_.empty() ? std::string("The camera refused the pre-roll frame rate.") : lastError_;
            undo();
            return fail(message);
        }
    }
    // Wait for the sensor to run the new period (a few frames after the request), so the 2 s are all at full speed.
    int64_t lastPeriodUs = 0;
    const bool periodSeen = session_->waitForFramePeriod(settings_.fps, 1000, &lastPeriodUs);
    if (!periodSeen)
        std::cerr << "ApertarCore storage preroll: the frame period did not reach " << static_cast<int64_t>(1000000.0 / settings_.fps)
                  << " us within 1 s (last_us=" << lastPeriodUs << "), starting anyway\n";

    session_->setPrerollTake(true);
    if (!session_->startRecording(mediaRoot_, settings_, AudioRecordingOptions{}, GyroRecordingOptions{}, &lastError_)) {
        session_->setPrerollTake(false);
        const std::string message = lastError_.empty() ? std::string("The pre-roll take could not start.") : lastError_;
        undo();
        return fail(message);
    }
    prerollSaved_ = saved;
    prerollFolder_ = session_->prerollClipFolder();
    prerollFps_ = settings_.fps;
    prerollTake_ = true;
    lastError_.clear();
    if (fpsOut) *fpsOut = prerollFps_;
    return true;
}

// The latched write error of the pre-roll take ("" while fine); no controller lock, safe while the take runs.
std::string CameraController::storagePrerollError() const
{
    if (!prerollTake_ || !session_)
        return {};
    return session_->recordingError();
}

// Stops the pre-roll take (every queued frame is written and synced first), counts and deletes the clip folder,
// and restores the settings it changed. `restored` is false when the restore failed (error says why).
CameraController::StoragePrerollResult CameraController::finishStoragePreroll()
{
    std::lock_guard<std::mutex> lock(mutex_);
    StoragePrerollResult result;
    if (!prerollTake_ || !session_) {
        result.error = "No storage pre-roll is running.";
        return result;
    }
    const bool mediumGone = mediaFaultMeansGone(session_->recordingFault());
    session_->stopRecording(mediumGone);
    result.error = session_->recordingError();
    result.fps = prerollFps_;
    result.frames = session_->prerollFramesWritten();
    result.dropped = session_->prerollFramesDropped();
    {
        // Measured over the frames the take enqueued: (n - 1) / (last - first) of the sensor timestamps.
        const auto measure = session_->prerollMeasure();
        result.measuredFps = apertar::storagepreroll::measuredFps(measure.frames, measure.firstUs, measure.lastUs);
        std::cerr << "ApertarCore storage preroll: requested_fps=" << prerollFps_ << " measured_fps=" << result.measuredFps
                  << " enqueued=" << measure.frames << " last_frame_us=" << measure.lastPeriodUs
                  << " echoed_min_us=" << measure.echoedUs << "\n";
    }
    std::error_code ec;
    if (!mediumGone && !prerollFolder_.empty()) {
        for (std::filesystem::recursive_directory_iterator it(prerollFolder_, std::filesystem::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            std::error_code sizeEc;
            if (it->is_regular_file(sizeEc))
                result.bytes += static_cast<uint64_t>(it->file_size(sizeEc));
        }
        ec.clear();
        std::filesystem::remove_all(prerollFolder_, ec);   // the folder is gone: the next take gets this clip number again
        if (ec && result.error.empty())
            result.error = "Could not delete the pre-roll clip: " + ec.message();
    }
    result.mediumGone = mediumGone;
    session_->setPrerollTake(false);
    session_->setPrerollFps(0.0);   // before the restore below, or the session would keep the pre-roll rate
    prerollTake_ = false;
    prerollFolder_.clear();
    if (prerollSaved_) {
        const CaptureSettings saved = *prerollSaved_;
        prerollSaved_.reset();
        if (std::abs(saved.fps - settings_.fps) > 0.0001 || saved.shutterUs != settings_.shutterUs) {
            const CameraState stateBefore = state_;
            if (!applySettingsLocked(saved, false, /*commit=*/false)) {
                state_ = stateBefore;
                if (result.error.empty())
                    result.error = "Could not restore the frame rate after the pre-roll: " + lastError_;
            }
        }
    }
    lastError_.clear();
    return result;
}

bool CameraController::capturePhoto(PhotoCaptureFormat format, unsigned count)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (timelapseActive() || (!simulateCamera_ && session_ && session_->hasPendingPhotoCaptures())) {
        setErrorLocked("Wait for the current capture to finish writing.");
        return false;
    }
    if (count < 1 || count > 10) {
        setErrorLocked("Photo burst count must be between 1 and 10.");
        return false;
    }
    if (usesStillBracketing(settings_)) count = 3;
    return queuePhotoCaptureLocked(format, {}, {}, count);
}

bool CameraController::queuePhotoCaptureLocked(PhotoCaptureFormat format, const std::string &basePath,
                                               std::function<void()> onSaved, unsigned count)
{
    if (recording_) {
        setErrorLocked("Stop recording to capture a photo.");
        return false;
    }

    if (state_ != CameraState::Ready) {
        setErrorLocked("Camera is not ready.");
        return false;
    }

    if (!simulateCamera_ && session_ && !session_->capturePhoto(mediaRoot_, settings_, format, &lastError_, basePath, std::move(onSaved), count))
        return false;
    if (simulateCamera_ && onSaved) onSaved();

    lastError_.clear();
    return true;
}

bool CameraController::startTimelapse(PhotoCaptureFormat format, double intervalSeconds)
{
#if APERTARCORE_HAS_LIBCAMERA
    if (!photoFormatIsTimelapseSafe(format)) {
        std::lock_guard<std::mutex> lock(mutex_);
        setErrorLocked("Timelapse formats: DNG, JPEG, PNG or TIFF.");
        return false;
    }
#endif

    if (!std::isfinite(intervalSeconds))
        return false;
    intervalSeconds = std::round(std::clamp(intervalSeconds, 0.1, 86400.0) * 10.0) / 10.0;

    std::string mediaRoot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (recording_) {
            setErrorLocked("Stop recording to start a timelapse.");
            return false;
        }

        if (state_ != CameraState::Ready) {
            setErrorLocked("Camera is not ready.");
            return false;
        }
        if (!timelapseActive() && !simulateCamera_ && session_ && session_->hasPendingPhotoCaptures()) {
            setErrorLocked("Wait for the current capture to finish writing before starting timelapse.");
            return false;
        }
        CaptureSettings next = settings_;
        next.photoModeEnabled = true;
        if (!settings_.photoModeEnabled)
            restoreModeGeometryLocked(next);
        next.timelapseExposureLimitUs = timelapseExposureLimitUs(intervalSeconds);
        next = clampCaptureSettings(next);
        if (next.shutterUs != settings_.shutterUs || next.photoModeEnabled != settings_.photoModeEnabled) {
            if (!applySettingsLocked(next, false)) return false;
        } else {
            settings_.timelapseExposureLimitUs = next.timelapseExposureLimitUs;
        }
        mediaRoot = mediaRoot_;
    }

    bool updatedActiveTimelapse = false;
    std::string activeFolderPath;
    {
        std::lock_guard<std::mutex> lock(timelapseMutex_);
        if (timelapseActive_) {
            timelapseFormat_ = format;
            timelapseIntervalSeconds_ = intervalSeconds;
            activeFolderPath = timelapseFolderPath_;
            updatedActiveTimelapse = true;
        }
    }
    if (updatedActiveTimelapse) {
        timelapseCv_.notify_all();
        emitTimelapseEvent(true, intervalSeconds, activeFolderPath);
        return true;
    }

    std::string folderPath;
    try {
        folderPath = allocateTimelapseFolder(mediaRoot).string();
    } catch (const std::exception &e) {
        std::lock_guard<std::mutex> lock(mutex_);
        setErrorLocked(e.what());
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(timelapseMutex_);
        timelapseStopRequested_ = false;
        timelapseActive_ = true;
        timelapseIntervalSeconds_ = intervalSeconds;
        timelapseFrameIndex_ = 1;
        timelapseShotCount_ = 0;
        ++timelapseSequence_;
        timelapseFormat_ = format;
        timelapseFolderPath_ = folderPath;
        emitTimelapseProgressLocked();
    }

    emitTimelapseEvent(true, intervalSeconds, folderPath);
    timelapseThread_ = std::thread(&CameraController::timelapseLoop, this);
    return true;
}

bool CameraController::stopTimelapse()
{
    std::string folderPath;
    double intervalSeconds = 0;
    {
        std::lock_guard<std::mutex> lock(timelapseMutex_);
        if (!timelapseActive_ && !timelapseThread_.joinable())
            return true;

        timelapseStopRequested_ = true;
        timelapseActive_ = false;
        intervalSeconds = timelapseIntervalSeconds_;
        folderPath = timelapseFolderPath_;
    }

    timelapseCv_.notify_all();
    if (timelapseThread_.joinable())
        timelapseThread_.join();

    emitTimelapseEvent(false, intervalSeconds, folderPath);
    return true;
}

bool CameraController::timelapseActive() const
{
    std::lock_guard<std::mutex> lock(timelapseMutex_);
    return timelapseActive_;
}

double CameraController::timelapseIntervalSeconds() const
{
    std::lock_guard<std::mutex> lock(timelapseMutex_);
    return timelapseIntervalSeconds_;
}

uint64_t CameraController::timelapseShotCount() const
{
    std::lock_guard<std::mutex> lock(timelapseMutex_);
    return timelapseShotCount_;
}

void CameraController::completeTimelapseShot(uint64_t sequence)
{
    std::lock_guard<std::mutex> lock(timelapseMutex_);
    // A pending exposure may finish after Stop, or after a new sequence starts.
    if (sequence != timelapseSequence_) return;
    ++timelapseShotCount_;
    emitTimelapseProgressLocked();
}

void CameraController::emitTimelapseProgressLocked()
{
    if (eventCallback_)
        eventCallback_("{\"event\":\"timelapse_progress\",\"timelapse_shot_count\":" +
                       std::to_string(timelapseShotCount_) + "}");
}

void CameraController::timelapseLoop()
{
    while (true) {
        PhotoCaptureFormat format = PhotoCaptureFormat::Dng;
        double intervalSeconds = 1;
        std::string folderPath;
        uint64_t frameIndex = 1;
        uint64_t sequence = 0;
        {
            std::lock_guard<std::mutex> lock(timelapseMutex_);
            if (timelapseStopRequested_)
                break;

            format = timelapseFormat_;
            intervalSeconds = std::max(0.1, timelapseIntervalSeconds_);
            folderPath = timelapseFolderPath_;
            frameIndex = timelapseFrameIndex_;
            sequence = timelapseSequence_;
        }

        const std::string basePath = timelapseFrameBasePath(folderPath, frameIndex).string();
        bool queued = false;
        std::string queueError;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!simulateCamera_ && session_ && session_->hasPendingPhotoCaptures()) {
                queueError = "Previous still is still exposing or writing.";
            } else {
                queued = queuePhotoCaptureLocked(format, basePath,
                    [this, sequence] { completeTimelapseShot(sequence); });
            }
            queueError = lastError_;
        }

        if (queued) {
            {
                std::lock_guard<std::mutex> lock(timelapseMutex_);
                if (timelapseFrameIndex_ == frameIndex)
                    ++timelapseFrameIndex_;
            }
            emitTimelapseFrameEvent(frameIndex);
        } else {
            std::cerr << "ApertarCore timelapse skipped frame "
                      << frameIndex << ": " << queueError << "\n";
        }

        std::unique_lock<std::mutex> lock(timelapseMutex_);
        timelapseCv_.wait_for(lock, std::chrono::milliseconds(std::llround(intervalSeconds * 1000)), [this, intervalSeconds] {
            return timelapseStopRequested_ || timelapseIntervalSeconds_ != intervalSeconds;
        });
        if (timelapseStopRequested_)
            break;
    }
}

CameraController::TakeSnapshot CameraController::takeSnapshot() const
{
    TakeSnapshot out;
    if (const int64_t first = takeInfo_.firstSlot.load(std::memory_order_acquire); first != TakeInfo::kNone)
        out.firstSlot = first;
    if (const int64_t last = takeInfo_.lastSlot.load(std::memory_order_acquire); last != TakeInfo::kNone)
        out.lastSlot = last;
    std::lock_guard<std::mutex> lock(takeInfo_.nameMutex);
    out.clipName = takeInfo_.clipName;
    return out;
}

bool CameraController::stopRecording(int64_t stopUs)
{
    // A stop_us (design 6.2) waits for the gate to see the stop slot. It must not hold the controller lock: the
    // drain below holds it for seconds, and a poll should still answer while the last frames arrive. The session
    // is not replaced while a command runs (the App serialises commands), so the pointer stays good.
    if (stopUs > 0) {
        CameraSession *waiting = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (recording_ && !simulateCamera_ && !prerollTake_)
                waiting = session_.get();
        }
        if (waiting)
            waiting->waitForStopSlot(stopUs);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!recording_)
        return true;

    recording_ = false;
    state_ = CameraState::Ready;
    // A buffer safety stop: the take is over now, but the drain below can take seconds with this mutex held. Tell the
    // UIs recording=false at once (REC off, tally off); the drain's own event is then only sent if it brings an error.
    const bool announcedEarly = bufferbudget::safetyStopState().active.load(std::memory_order_acquire);
    if (announcedEarly)
        emitRecordingEventLocked();
    if (!simulateCamera_ && session_)
        session_->stopRecording();
    restoreFpsAfterRampLocked();
    lastError_ = !simulateCamera_ && session_ ? session_->recordingError() : std::string();
    recordingFaultName_ = !simulateCamera_ && session_ ? mediaFaultName(session_->recordingFault()) : "";
    recordingFailureReported_ = !lastError_.empty();
    recordingFailureMessage_ = lastError_;
    if (!announcedEarly || !lastError_.empty())
        emitRecordingEventLocked();
    const std::string takeError = lastError_;
    ladderReapplyLocked();   // a lever or the storage changed in the take: the mode follows now
    lastError_ = takeError;
    return lastError_.empty();
}

bool CameraController::checkRecordingFailure()
{
    std::lock_guard lock(mutex_);
    if (simulateCamera_ || !session_ || recordingFailureReported_ || prerollTake_ ||   // a pre-roll's failure is the pre-roll thread's to report
        (state_ != CameraState::Ready && state_ != CameraState::Recording)) return false;
    const MediaFault sessionFault = session_->recordingFault();
    const std::string error = externalFailureMessage_.empty() ? session_->recordingError() : externalFailureMessage_;
    if (error.empty()) return false;
    const bool mediumGone = externalMediumGone_ || mediaFaultMeansGone(sessionFault);
    recordingFailureReported_ = true;
    recordingFaultName_ = mediumGone ? mediaFaultName(MediaFault::Removed) : mediaFaultName(sessionFault);
    std::cerr << "ApertarCore recording failure: fault=" << (recordingFaultName_.empty() ? "write_error" : recordingFaultName_)
              << " medium_gone=" << (mediumGone ? 1 : 0) << " message=" << error << "\n";
    session_->stopRecording(mediumGone);
    recording_ = false;
    state_ = CameraState::Ready;
    restoreFpsAfterRampLocked();
    lastError_ = error;
    recordingFailureMessage_ = error;
    emitRecordingEventLocked();
    ladderReapplyLocked();   // a lever or the storage changed in the take: the mode follows now
    lastError_ = error;
    return true;
}

// Called by the media watcher when the mount root stops answering while a take
// runs. The supervisor (checkRecordingFailure) then ends the take through the
// same path a failed write takes, with the medium marked gone.
bool CameraController::flagMediaFault(const std::string &message, bool mediumGone)
{
    std::lock_guard lock(mutex_);
    if (!recording_ || recordingFailureReported_ || !externalFailureMessage_.empty())
        return false;
    externalFailureMessage_ = message.empty() ? std::string("Media removed during recording.") : message;
    externalMediumGone_ = mediumGone;
    return true;
}

std::string CameraController::recordingFaultName() const
{
    std::lock_guard lock(mutex_);
    return recordingFaultName_;
}

bool CameraController::mediaWritesPending() const
{
    std::lock_guard lock(mutex_);
    return !simulateCamera_ && session_ && session_->hasPendingPhotoCaptures();
}

CameraController::MediaWriteStatus CameraController::mediaWriteStatus() const
{
    std::lock_guard lock(mutex_);
    return !simulateCamera_ && session_ ? session_->mediaWriteStatus() : MediaWriteStatus{};
}

bool CameraController::cdngLogApplicableLocked() const
{
    return !simulateCamera_ && session_ && session_->cdngLogApplicable(settings_);
}

bool CameraController::cdngLogApplicable() const
{
    std::lock_guard lock(mutex_);
    return cdngLogApplicableLocked();
}

// Called about 5 times a second from the HTTP and watcher threads. The numbers come from the write queue's
// lock-free gauge. Only the mode needs the controller's settings, so it is read under try_lock: while the
// command path holds the mutex (including the whole drain after a take stops) the last answer is reused.
CameraController::FrameBufferStatus CameraController::frameBufferStatus() const
{
    FrameBufferGauge &gauge = frameBufferGauge();
    FrameBufferStatus out;
    out.used = gauge.used.load(std::memory_order_relaxed);
    out.capacity = gauge.capacity.load(std::memory_order_relaxed);
    out.recording = gauge.active.load(std::memory_order_acquire);
    bool frames;
    if (std::unique_lock lock(mutex_, std::try_to_lock); lock.owns_lock()) {
        const RecordingFormat format = settings_.recordingFormat;
        frames = !simulateCamera_ && !settings_.photoModeEnabled &&
            (format == RecordingFormat::Cdng || format == RecordingFormat::LossyDng || format == RecordingFormat::Mlv);
        gauge.framesMode.store(frames, std::memory_order_relaxed);
    } else {
        frames = gauge.framesMode.load(std::memory_order_relaxed);
    }
    if (out.used > 0 || out.recording)
        frames = true;  // frames are queued right now, whatever the last answer was
    if (!frames) {
        out.used = 0;
        out.capacity = 0;
        out.recording = false;
        return out;
    }
    out.mode = gauge.ram.load(std::memory_order_relaxed) ? "ram" : "frames";
    out.used = std::min(out.used, out.capacity);
    return out;
}

bool CameraController::rawTakeActive() const
{
    return frameBufferGauge().active.load(std::memory_order_acquire);
}

CameraController::StillExposureStatus CameraController::stillExposureStatus() const
{
    std::lock_guard lock(mutex_);
    return !simulateCamera_ && session_ ? session_->stillExposureStatus() : StillExposureStatus{};
}

std::string CameraController::photoWriteError() const
{
    std::lock_guard lock(mutex_);
    return !simulateCamera_ && session_ ? session_->photoWriteError() : std::string{};
}

CameraState CameraController::state() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

CaptureSettings CameraController::settings() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    CaptureSettings result = settings_;
    result.exposureCompensationAvailable = simulateCamera_ || (session_ && session_->exposureCompensationAvailable());
    result.cdngLogApplied = cdngLogApplicableLocked();
    if (!simulateCamera_ && session_) {
        result.whiteBalanceMeasured = session_->measuredWhiteBalance();
        if (const float gain = session_->measuredAnalogueGain(); std::isfinite(gain) && gain > 0.0f)
            result.isoMeasured = static_cast<uint32_t>(std::lround(gain * 100.0f));
    }
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    result.isoMax = maximumIsoForSettings(result, family);
    result.fpsMax = maximumFpsForSettings(result, family);
    fillCameraIdentity(result);
    fillLimitFieldsLocked(result);
    fillLadderFieldsLocked(result);
    fillClipNameExampleLocked(result);
    return result;
}

std::string CameraController::sensorName() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (simulateCamera_)
        return "Simulated Sensor";
    if (!session_)
        return "Unknown";
    return sensorFamilyName(session_->sensorFamily());
}

std::vector<CameraController::SensorMode> CameraController::sensorModes() const
{
    std::lock_guard<std::mutex> lock(probedSensorModesMutex);
    return probedSensorModes;
}

bool CameraController::sensorMono() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return !simulateCamera_ && session_ && session_->monochromeSensor();
}

CameraController::SensorBinning CameraController::sensorBinning() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (simulateCamera_ || !session_)
        return {};
    return session_->sensorBinning();
}

bool CameraController::isRecording() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return recording_;
}

std::string CameraController::lastError() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return lastError_;
}

PhaseLockStatus CameraController::phaseLockStatus() const
{
    std::lock_guard lock(mutex_);
    if (simulateCamera_ || !session_)
        return {};
    return session_->phaseLockStatus();
}

std::string CameraController::recordingError() const
{
    std::lock_guard lock(mutex_);
    return recordingFailureMessage_;
}

bool CameraController::applyCapturePreset(const CaptureSettings &requested, const std::function<bool()> &commitUi)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (recording_ || timelapseActive() || state_ != CameraState::Ready) {
        setErrorLocked("Stop recording/timelapse and wake the camera before loading a preset.");
        return false;
    }
    if (!simulateCamera_ && session_ && session_->hasPendingPhotoCaptures()) {
        setErrorLocked("Wait for still captures to finish before loading a preset.");
        return false;
    }
    const Resolution presetResolution = requested.resolution;
    if (!validateResolution(presetResolution)) return false;
    rampNominalShutterUs_ = 0; // a preset brings its own shutter
    CaptureSettings next = supportedRecordingSettings(requested);
    next.resolution = presetResolution;
    next.tuningFile = normalizeTuningFilePath(next.tuningFile);
    if (!validateTuningFilePath(next.tuningFile, &lastError_)) return false;
    // A preset never carries Dynamic resolution; a snapshot taken before an edit must not bring the old one back.
    next.dynresEnabled = settings_.dynresEnabled;
    next.dynresModes = settings_.dynresModes;
    next.dynresAspects = settings_.dynresAspects;
    next.dynresOrder = settings_.dynresOrder;
    next.dynresTdnOff = settings_.dynresTdnOff;
    next.dynresTdnRestore = next.dynresTdnRestore || settings_.dynresTdnRestore;   // the preset's own rewrite may have turned TDN off
    const CaptureSettings previous = settings_;
    const bool tuningChanged = next.tuningFile != previous.tuningFile;
    const bool reconfigure = tuningChanged || next.photoModeEnabled != previous.photoModeEnabled || next.recordingFormat != previous.recordingFormat ||
        next.resolution.width != previous.resolution.width || next.resolution.height != previous.resolution.height ||
        next.rawBitDepth != previous.rawBitDepth || next.h264Resolution.width != previous.h264Resolution.width ||
        next.h264Resolution.height != previous.h264Resolution.height;
    if (tuningChanged) applyProcessTuningFile(next.tuningFile);
    // Apply the complete mode once; intermediate modes must not clamp FPS/ISO.
    const bool applied = applySettingsLocked(next, reconfigure, false);
    if (!applied && state_ != CameraState::Error) {
        // Validation/busy rejection never changed the session. Restarting here
        // would stop an in-flight burst despite the pending-capture guard.
        if (tuningChanged) applyProcessTuningFile(previous.tuningFile);
        return false;
    }
    if (applied) {
#if APERTARCORE_HAS_LIBCAMERA
        // Without a reconfigure the Clear HDR knobs reach the sensor only through this
        // push, as commitHdrKnobsLocked() does; a failed write keeps the stored values,
        // which the next camera start applies.
        if (!reconfigure && !simulateCamera_ && session_ && settings_.clearHdr &&
            (settings_.hdrThresholdHigh != previous.hdrThresholdHigh ||
             settings_.hdrThresholdLow != previous.hdrThresholdLow ||
             settings_.hdrBlend != previous.hdrBlend || settings_.hdrGainAdder != previous.hdrGainAdder)) {
            std::string hdrError;
            if (!applyImx585HdrControls(settings_, &hdrError))
                std::cerr << "ApertarCore preset: Clear HDR knobs not written to the sensor: " << hdrError << "\n";
        }
#endif
        if (!commitUi || commitUi()) {
            persistSettingsLocked();
            emitSettingsEventLocked();
            return true;
        }
        lastError_ = "Could not update shared UI settings from the preset.";
    }
    const auto error = lastError_;
    if (tuningChanged) applyProcessTuningFile(previous.tuningFile);
    if (!simulateCamera_ && session_) {
        std::string recoveryError;
        if (session_->reconfigure(previous, &recoveryError)) {
            settings_ = session_->currentSettings();
            state_ = CameraState::Ready;
        } else {
            lastError_ = error + "; recovery failed: " + recoveryError;
            return false;
        }
    } else settings_ = previous;
    lastError_ = error;
    emitSettingsEventLocked();
    return false;
}

bool CameraController::applySettingsLocked(CaptureSettings nextSettings, bool requiresReconfigure, bool commit)
{
    requiresReconfigure |= nextSettings.photoModeEnabled != settings_.photoModeEnabled;
    requiresReconfigure |= activeIspColorProfile(nextSettings) != activeIspColorProfile(settings_);
    requiresReconfigure |= nextSettings.clearHdr != settings_.clearHdr;
#if APERTARCORE_HAS_LIBCAMERA
    // Clear HDR 12-bit stores 12-bit codes in cDNG and linear 16-bit in MLV; the stream takes the depth at configure.
    requiresReconfigure |= storageRawBitDepthForSettings(nextSettings) != storageRawBitDepthForSettings(settings_);
#endif
    if (!nextSettings.photoModeEnabled) nextSettings.timelapseExposureLimitUs = 0;
    if (nextSettings.timelapseExposureLimitUs)
        nextSettings.shutterUs = std::min(nextSettings.shutterUs, nextSettings.timelapseExposureLimitUs);
    if (!simulateCamera_ && session_ && (requiresReconfigure || (settings_.photoModeEnabled &&
        (settings_.longExposureEnabled || settings_.bracketingEnabled || nextSettings.bracketingEnabled))) &&
        session_->hasPendingPhotoCaptures()) {
        setErrorLocked("Wait for still captures to finish before changing camera mode or capture settings.");
        return false;
    }
    if (const char *error = unsupportedRecordingSettings(nextSettings)) {
        setErrorLocked(error);
        return false;
    }
    if (state_ == CameraState::Standby) {
        setErrorLocked("Wake the camera before changing capture settings.");
        return false;
    }
    if (prerollTake_) {
        setErrorLocked("Storage pre-roll is running. One moment.");
        return false;
    }
    if (!simulateCamera_ && session_) {
        const auto reconfigure = [&](const CaptureSettings &settings, std::string *error) {
            try {
                return session_->reconfigure(settings, error, settings.photoModeEnabled);
            } catch (const std::exception &e) {
                *error = e.what();
                return false;
            }
        };
        const bool applied = requiresReconfigure
            ? reconfigure(nextSettings, &lastError_)
            : session_->applyControls(nextSettings, &lastError_);
        if (!applied) {
            if (requiresReconfigure && commit) {
                const std::string switchError = lastError_.empty()
                    ? "Camera rejected the requested capture settings." : lastError_;
                std::string recoveryError;
                // Reconfiguration stops capture first. Keep the last working
                // mode usable when the replacement cannot allocate or configure.
                if (reconfigure(settings_, &recoveryError)) {
                    settings_ = session_->currentSettings();
                    state_ = CameraState::Ready;
                    lastError_ = switchError;
                    emitSettingsEventLocked();
                    return false;
                }
                lastError_ = switchError + "; recovery failed: " + recoveryError;
            }
            state_ = CameraState::Error;
            if (commit) emitLogAppliedIfChangedLocked();
            return false;
        }
    }

    settings_ = simulateCamera_
        ? sanitizeSettingsForSensor(nextSettings, SensorFamily::Unknown)
        : session_->currentSettings();
    if (simulateCamera_)
        constrainExposureMetering(settings_, std::getenv("LIBCAMERA_RPI_TUNING_FILE")
            ? activeTuningExposureMeteringModes() : 7);
    if (commit) persistSettingsLocked();
    lastError_.clear();
    if (commit) emitSettingsEventLocked();
    return true;
}

void CameraController::persistSettingsLocked()
{
    // What is saved is the Record format (the operator's), not the format a Dynamic resolution step runs: the other
    // format's profile is not overwritten, and a restart finds the camera in the Record format.
    const CaptureSettings saved = inRecordFormat(settings_);
    if (saved.photoModeEnabled)
        stillSettings_ = saved;
    else
        formatSettings_[settingsProfileFormat(saved.recordingFormat)] = saved;
    {
        // The primary fell back to another port's camera (recordOpenedCamera): cam0's saved settings stay as they are.
        auto &camera = cameraSelection();
        std::lock_guard<std::mutex> lock(camera.mutex);
        if (camera.noPersist)
            return;
    }
    captureSettingsPersister().schedule(saved, formatSettings_, stillSettings_);
}

void CameraController::restoreModeGeometryLocked(CaptureSettings &next) const
{
    const CaptureSettings *saved = nullptr;
    if (next.photoModeEnabled) {
        if (stillSettings_) saved = &*stillSettings_;
        else if (!isProcessedVideoFormat(settings_.recordingFormat)) saved = &settings_;
    } else {
        const auto profile = formatSettings_.find(settingsProfileFormat(recordChoiceOf(next).format));   // the Record format's profile
        if (profile != formatSettings_.end()) saved = &profile->second;
    }
    const CaptureSettings fallback;
    if (!saved) saved = &fallback;
    next.resolution = saved->resolution;
    next.rawBitDepth = saved->rawBitDepth;
    next.clearHdr = saved->clearHdr;
    next.fps = saved->fps;
}

bool CameraController::validateResolution(Resolution resolution)
{
    // The IMX283 sizes are offered on an IMX283 (or while the sensor is still unknown or simulated), not on the others.
    const SensorFamily sensorFamily = (!simulateCamera_ && session_)
        ? session_->sensorFamily()
        : SensorFamily::Unknown;
    const bool imx283Possible = sensorFamily == SensorFamily::Imx283 || sensorFamily == SensorFamily::Unknown;
    if ((resolution.width == 1332 && resolution.height == 990) ||
        (resolution.width == 2028 && resolution.height == 1080) ||
        (resolution.width == 2028 && resolution.height == 1520) ||
        (resolution.width == 4056 && resolution.height == 2160) ||
        (resolution.width == 4056 && resolution.height == 3040) ||
        isImx477Resolution(resolution) ||
        isImx294Resolution(resolution) ||
        (imx283Possible && isImx283Resolution(resolution)) ||
        isImx585LowResolutionAlias(resolution) ||
        isImx585HighResolutionAlias(resolution) ||
        isImx585LegacyCropResolution(resolution)) {
        return true;
    }

    // The rest of the IMX585 tables (2880x2160, 2048x1152 ...) is for an IMX585, or while the sensor is unknown.
    if ((sensorFamily == SensorFamily::Imx585 || sensorFamily == SensorFamily::Unknown) && isImx585KnownResolution(resolution))
        return true;

    setErrorLocked("Unsupported resolution.");
    return false;
}

void CameraController::setErrorLocked(std::string error)
{
    lastError_ = std::move(error);
    state_ = state_ == CameraState::Offline ? CameraState::Offline : state_;
}

void CameraController::emitSettingsEventLocked()
{
    settings_.exposureCompensationAvailable = simulateCamera_ || (session_ && session_->exposureCompensationAvailable());
    settings_.whiteBalanceAvailable = simulateCamera_ ||
        ((!session_ || !session_->monochromeSensor()) && activeTuningHasCalibratedWhiteBalance());
    const SensorFamily family = (!simulateCamera_ && session_) ? session_->sensorFamily() : SensorFamily::Unknown;
    settings_.isoMax = maximumIsoForSettings(settings_, family);
    settings_.fpsMax = maximumFpsForSettings(settings_, family);
    fillCameraIdentity(settings_);
    fillLimitFieldsLocked(settings_);
    fillLadderFieldsLocked(settings_);
    fillClipNameExampleLocked(settings_);
    settings_.cdngLogApplied = cdngLogApplicableLocked();
    lastEmittedLogApplied_ = settings_.cdngLogApplied;
    if (eventCallback_)
        eventCallback_(settingsEvent(settings_));
}

// The event-driven UIs (HDMI monitor, touch UI) learn cdng_log_applied only from settings events. If the
// answer moved since the last event without one being sent, send it once; never during a take or pre-roll.
void CameraController::emitLogAppliedIfChangedLocked()
{
    if (recording_ || prerollTake_.load() || !lastEmittedLogApplied_) return;
    if (cdngLogApplicableLocked() != *lastEmittedLogApplied_) emitSettingsEventLocked();
}

void CameraController::emitRecordingEventLocked()
{
    if (!eventCallback_)
        return;

    std::ostringstream out;
    out << "{\"event\":\"recording\",\"active\":" << (recording_ ? "true" : "false")
        << ",\"recording_has_dropped_frames\":" << (recordingDropWarning_.dropped() ? "true" : "false")
        << ",\"recording_dropped_frames\":" << recordingDropWarning_.droppedFrames()
        << ",\"error\":\"" << apertar::escapeJson(lastError_) << "\""
        << ",\"fault\":\"" << recordingFaultName_ << "\"}";
    eventCallback_(out.str());
}

void CameraController::emitTimelapseEvent(bool active, double intervalSeconds, const std::string &folderPath)
{
    if (!eventCallback_)
        return;

    std::ostringstream out;
    out << "{\"event\":\"timelapse\""
        << ",\"active\":" << (active ? "true" : "false")
        << ",\"interval_seconds\":" << intervalSeconds
        << ",\"folder\":\"";

    for (char ch : folderPath) {
        switch (ch) {
        case '\\': out << "\\\\"; break;
        case '"': out << "\\\""; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default: out << ch; break;
        }
    }

    out << "\"}";
    eventCallback_(out.str());
}

void CameraController::emitTimelapseFrameEvent(uint64_t frameIndex)
{
    if (!eventCallback_)
        return;

    std::ostringstream out;
    out << "{\"event\":\"timelapse_frame\",\"index\":" << frameIndex << "}";
    eventCallback_(out.str());
}

} // namespace apertar
