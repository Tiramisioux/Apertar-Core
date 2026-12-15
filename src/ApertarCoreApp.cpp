#include "ApertarCoreApp.hpp"
#include "util/CfeHat.hpp"
#include "util/MediaIntent.hpp"
#include "util/StoragePreroll.hpp"
#include "util/ClipName.hpp"
#include "util/DualSensorSettings.hpp"
#include <apertar/core/PreviewExposureReference.hpp>
#include <apertar/core/RecordingCapabilities.hpp>
#include "camera/CameraPort.hpp"
#include "camera/ExposureMetering.hpp"
#include "ipc/Cam1State.hpp"
#include "ipc/Cam1Texts.hpp"
#include "ipc/CommandClasses.hpp"
#include "ipc/JsonKeys.hpp"
#include "ipc/Cam1Names.hpp"
#include "ipc/TakePlan.hpp"
#include "util/TakeSlots.hpp"
#include "hardware/ActionCatalog.hpp"
#include "hardware/Cef168Lens.hpp"
#include "hardware/ControlsModel.hpp"
#include "hardware/GpioChipInfo.hpp"
#include "hardware/I2cProbe.hpp"
#include "hardware/HardwareConfigStore.hpp"
#include "hardware/ButtonActionList.hpp"
#include "hardware/BootConfigText.hpp"
#include "camera/TuningAf.hpp"
#include <sys/utsname.h>
#include "hardware/Mpu6050RecordingSession.hpp"
#include "web/WebControlPage.hpp"
#include "util/SettingsFile.hpp"
#include "audio/AudioSample.hpp"
#include "audio/TimestampedAudioCapture.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <ifaddrs.h>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <net/if.h>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <linux/i2c-dev.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__aarch64__) || defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#if APERTARCORE_HAS_TURBOJPEG
#include <turbojpeg.h>
#elif APERTARCORE_HAS_JPEG
#include <jpeglib.h>
#endif

#include <csignal>
#include <functional>

#include "playback/ClipProbe.hpp"
#include "cdng/ClipMerge.hpp"
#include "cdng/FramePath.hpp"
#include "playback/PlaybackFrames.hpp"
#include "playback/PlaybackHold.hpp"

namespace apertar {
namespace {

constexpr uint32_t kWebPreviewMaxWidth = 640;
constexpr uint32_t kWebPreviewMaxHeight = 360;
constexpr double kWebPreviewMaxFps = 30.0;
constexpr int kWebPreviewJpegQuality = 75;

// The web preview's rate while a raw take runs (APERTAR_WEB_PREVIEW_RECORDING_FPS): default the normal 30,
// 0 = no web preview frames while recording. The downsample for it runs on libcamera's completion thread
// (about 0.2 to 0.5 ms per frame measured idle in the kb), so this is the A/B knob for its share of the
// WebUI-open drops (kb working/dng-chain, V/H4).
double webPreviewRecordingFps()
{
    static const double fps = []() {
        const char *text = std::getenv("APERTAR_WEB_PREVIEW_RECORDING_FPS");
        if (!text || !*text)
            return kWebPreviewMaxFps;
        char *end = nullptr;
        const double parsed = std::strtod(text, &end);
        if (end == text || *end != '\0' || !std::isfinite(parsed) || parsed < 0.0 || parsed > kWebPreviewMaxFps)
            return kWebPreviewMaxFps;
        return parsed < 0.5 ? 0.0 : parsed;
    }();
    return fps;
}
constexpr size_t kMaxEditableHardwareConfigBytes = 256 * 1024;

std::string resolveExecutablePath(std::initializer_list<const char *> candidates,
                                  const char *fallbackName)
{
    for (const char *candidate : candidates) {
        if (candidate && ::access(candidate, X_OK) == 0)
            return candidate;
    }

    return fallbackName ? std::string(fallbackName) : std::string();
}

std::string existingExecutablePath(std::initializer_list<const char *> candidates)
{
    for (const char *candidate : candidates) {
        if (candidate && ::access(candidate, X_OK) == 0)
            return candidate;
    }
    return {};
}

const std::string &timedatectlProgram()
{
    static const std::string path = resolveExecutablePath(
        {"/usr/bin/timedatectl",
         "/bin/timedatectl",
         "/usr/sbin/timedatectl",
         "/sbin/timedatectl"},
        "timedatectl");
    return path;
}

const std::string &hwclockProgram()
{
    static const std::string path = resolveExecutablePath(
        {"/usr/sbin/hwclock",
         "/sbin/hwclock",
         "/usr/bin/hwclock",
         "/bin/hwclock"},
        "hwclock");
    return path;
}

std::string okReply(int id, const std::string &body = {})
{
    std::ostringstream out;
    out << "{\"ok\":true";
    if (id >= 0)
        out << ",\"id\":" << id;
    if (!body.empty())
        out << "," << body;
    out << "}";
    return out.str();
}

std::string errorReply(int id, const std::string &message)
{
    std::ostringstream out;
    out << "{\"ok\":false";
    if (id >= 0)
        out << ",\"id\":" << id;
    out << ",\"error\":\"" << escapeJson(message) << "\"}";
    return out.str();
}

std::string imuStatusBody(bool includeLiveSample)
{
    const Mpu6050RecordingSession::ConfigSnapshot imu =
        Mpu6050RecordingSession::configuredSensorSnapshot(includeLiveSample);
    std::ostringstream out;
    out << "\"imu\":{"
        << "\"enabled\":" << (imu.enabled ? "true" : "false")
        << ",\"driver\":\"" << escapeJson(imu.driver) << "\""
        << ",\"driver_label\":\"" << escapeJson(imu.driverLabel) << "\""
        << ",\"sync_mode\":\"" << escapeJson(imu.syncMode) << "\""
        << ",\"bus\":" << imu.busNumber
        << ",\"address\":" << imu.address
        << ",\"address_hex\":\"0x" << std::hex << imu.address << std::dec << "\""
        << ",\"sample_rate_hz\":" << imu.sampleRateHz
        << ",\"gyro_range_dps\":" << imu.gyroRangeDps
        << ",\"accel_range_g\":" << imu.accelRangeG
        << ",\"orientation\":\"" << escapeJson(imu.orientation) << "\""
        << ",\"sync_offset_ms\":" << std::fixed << std::setprecision(3) << imu.syncOffsetMs
        << ",\"sync_offset_text\":\"" << escapeJson(imu.syncOffsetText) << "\""
        << ",\"level_reference_set\":" << (imu.levelReferenceSet ? "true" : "false")
        << ",\"level_reference_text\":\"" << escapeJson(imu.levelReferenceText) << "\""
        << ",\"level_accel_x_g\":" << std::fixed << std::setprecision(4) << imu.levelAccelXG
        << ",\"level_accel_y_g\":" << std::fixed << std::setprecision(4) << imu.levelAccelYG
        << ",\"level_accel_z_g\":" << std::fixed << std::setprecision(4) << imu.levelAccelZG
        << ",\"live_available\":" << (imu.liveAvailable ? "true" : "false")
        << ",\"live_status_text\":\"" << escapeJson(imu.liveStatusText) << "\""
        << ",\"accel_x_g\":" << std::fixed << std::setprecision(3) << imu.accelXG
        << ",\"accel_y_g\":" << std::fixed << std::setprecision(3) << imu.accelYG
        << ",\"accel_z_g\":" << std::fixed << std::setprecision(3) << imu.accelZG
        << ",\"gyro_x_dps\":" << std::fixed << std::setprecision(2) << imu.gyroXDps
        << ",\"gyro_y_dps\":" << std::fixed << std::setprecision(2) << imu.gyroYDps
        << ",\"gyro_z_dps\":" << std::fixed << std::setprecision(2) << imu.gyroZDps
        << ",\"config_path\":\"" << escapeJson(imu.configPath) << "\""
        << "}";
    return out.str();
}

// The configured sensor mode's binning, as CameraController::SensorBinning describes it.
std::string sensorBinningBody(const CameraController::SensorBinning &binning)
{
    std::ostringstream out;
    out << "\"sensor_binning\":" << binning.factor
        << ",\"sensor_binning_source\":\"" << escapeJson(binning.source) << "\""
        << ",\"sensor_crop\":\"" << escapeJson(binning.crop) << "\"";
    return out.str();
}

std::string jsonNumberArray(const std::vector<double> &values);

// The write buffer as flat JSON members (state, GET /api/buffer, the "buffer" event). The unit of used and
// capacity is what buffer_mode names: frames in "frames" mode, bytes in "ram" mode (buffer_unit); "none" = no bar.
std::string bufferFillText(uint64_t used, uint64_t capacity)
{
    const double fill = capacity > 0 ? std::min(1.0, static_cast<double>(used) / static_cast<double>(capacity)) : 0.0;
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << fill;
    return out.str();
}

// buffer_setting = what the file (or APERTAR_CDNG_BUFFER) asks for at the next take; buffer_note = the last take's
// plan line when ram was asked for ("" otherwise). buffer_mode above stays the active mode. Both are in the "buffer"
// event, GET /api/buffer, the web state and (settingsBody) get_state. buffer_stop_percent = the safety stop threshold of
// the active/last take (0 = off); buffer_safety_stop = true from the safety stop until the queue has drained or the
// next take starts. buffer_flush_discarded = frames of the previous clip thrown away because record was pressed during
// the safety-stop flush (0 normally, kept until the next safety stop). All atomics: no lock. storage_preroll_active / storage_preroll_fps (the fps the pre-roll applied, 0 when none) / storage_preroll_last: the storage pre-roll's
// state (see runStoragePreroll), an atomic and a short string under a tiny mutex: no controller lock either.
std::string bufferSettingMembers()
{
    const bufferbudget::BufferSettingSnapshot snapshot = bufferbudget::bufferSettingSnapshot();
    const bufferbudget::SafetyStopState &stop = bufferbudget::safetyStopState();
    return "\"buffer_setting\":\"" + escapeJson(snapshot.setting) + "\",\"buffer_note\":\"" + escapeJson(snapshot.note) + "\""
        + ",\"buffer_safety_stop\":" + (stop.active.load(std::memory_order_acquire) ? "true" : "false")
        + ",\"buffer_stop_percent\":" + std::to_string(stop.stopPercent.load(std::memory_order_acquire))
        + ",\"buffer_flush_discarded\":" + std::to_string(stop.flushDiscarded.load(std::memory_order_acquire))
        + ",\"storage_preroll_active\":" + (storagepreroll::prerollActive() ? "true" : "false")
        + ",\"storage_preroll_auto\":" + (storagepreroll::prerollAutomatic() ? "true" : "false")
        + ",\"storage_preroll_auto_env\":" + (storagepreroll::prerollAutomaticFromEnv() ? "true" : "false")
        + ",\"storage_preroll_fps\":" + storagepreroll::prerollFpsText(storagepreroll::prerollFps())
        + ",\"storage_preroll_last\":\"" + escapeJson(storagepreroll::prerollLast()) + "\""
        + ",\"frames_per_folder\":" + std::to_string(bufferbudget::framesPerFolderRequest().load(std::memory_order_acquire))
        + ",\"split_mode\":\"" + bufferbudget::splitModeName(bufferbudget::splitModeRequest().load(std::memory_order_acquire)) + "\""
        + ",\"frames_per_folder_env\":" + (std::getenv("APERTAR_CDNG_FRAMES_PER_FOLDER") && *std::getenv("APERTAR_CDNG_FRAMES_PER_FOLDER") ? "true" : "false")
        + ",\"clip_merge_enabled\":" + (bufferbudget::clipMergeRequest().load(std::memory_order_acquire) ? "true" : "false")
        + ",\"clip_merge_env_off\":" + (bufferbudget::clipMergeEnvOff(std::getenv("APERTAR_CLIP_MERGE")) ? "true" : "false");
}

// Re-read the request after the hardware file changed (a save, or set_buffer_mode). The camera republishes it, with
// the note, at the next take's start.
void refreshBufferRequest()
{
    bufferbudget::publishBufferRequest(bufferbudget::requestedBufferMode(
        std::getenv("APERTAR_CDNG_BUFFER"), bufferbudget::parseBufferConf(hardware::configStore().currentText())));
    // The automatic pre-roll switch rides on the same refresh: published as atomics, so no reader parses the file.
    storagepreroll::publishAutomatic(std::getenv("APERTAR_STORAGE_PREROLL"),
        storagepreroll::parsePrerollConf(hardware::configStore().currentText()));
    // frames_per_folder and clip_merge ride on it too ([storage]; the camera reads frames_per_folder again at each take).
    const bufferbudget::BufferConf storageConf = bufferbudget::parseBufferConf(hardware::configStore().currentText());
    bufferbudget::framesPerFolderRequest().store(
        bufferbudget::requestedFramesPerFolder(std::getenv("APERTAR_CDNG_FRAMES_PER_FOLDER"), storageConf), std::memory_order_release);
    bufferbudget::splitModeRequest().store(
        bufferbudget::requestedSplitMode(std::getenv("APERTAR_CDNG_FRAMES_PER_FOLDER"), storageConf), std::memory_order_release);
    bufferbudget::clipMergeRequest().store(
        bufferbudget::requestedClipMerge(std::getenv("APERTAR_CLIP_MERGE"), storageConf), std::memory_order_release);
}

// Record pressed while the safety-stop thread drains the previous take: cut that flush short, lock-free. Called before
// ANY lock the drain holds (hardwareActionMutex_ for the buttons, commandMutex_ for everything) so it cannot wait on them.
// Only the safety-stop flush is affected; a normal stop's drain and the pre-roll never set the flag.
void abortSafetyStopFlushForRecord(const std::string &commandName)
{
    if (commandName != "record_start" || !bufferbudget::safetyStopState().active.load(std::memory_order_acquire))
        return;
    const int64_t discarded = bufferbudget::abortSafetyStopFlush();
    if (discarded >= 0)
        std::cerr << "ApertarCore buffer: flush aborted by record, " << discarded
                  << " unwritten frames of the previous clip discarded\n";
}

std::string bufferMembers(uint64_t used, uint64_t capacity, const std::string &mode)
{
    std::ostringstream out;
    out << "\"buffer_used\":" << used
        << ",\"buffer_capacity\":" << capacity
        << ",\"buffer_fill\":" << bufferFillText(used, capacity)
        << ",\"buffer_mode\":\"" << escapeJson(mode) << "\""
        << ",\"buffer_unit\":\"" << (mode == "ram" ? "bytes" : "frames") << "\""
        << "," << bufferSettingMembers();
    return out.str();
}

std::string settingsBody(const CaptureSettings &settings)
{
    std::ostringstream out;
    out << "\"resolution\":\"" << settings.resolution.toString() << "\""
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
        << ",\"ladder_tops\":" << jsonNumberArray(settings.ladderTops)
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
        << ",\"recording_capabilities\":" << recordingCapabilitiesJson()
        << ",\"recording_format\":\"" << toString(settings.recordingFormat) << "\""
        << ",\"record_format\":\"" << toString(recordChoiceOf(settings).format) << "\""   // the Record format: a Dynamic resolution step may record in another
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
        << ",\"clear_hdr\":" << (settings.clearHdr ? "true" : "false")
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
        << ",\"hdr_threshold_high\":" << settings.hdrThresholdHigh
        << ",\"hdr_threshold_low\":" << settings.hdrThresholdLow
        << ",\"hdr_blend\":" << settings.hdrBlend
        << ",\"hdr_gain_adder\":" << settings.hdrGainAdder
        << ",\"raw_bit_depth\":" << settings.rawBitDepth
        << ",\"h264_resolution\":\"" << (settings.h264Resolution.width > 0 && settings.h264Resolution.height > 0
                                             ? settings.h264Resolution.toString()
                                             : "match") << "\""
        << ",\"h264_width\":" << settings.h264Resolution.width
        << ",\"h264_height\":" << settings.h264Resolution.height
        << ",\"timecode_mode\":\"" << toString(settings.timecodeMode) << "\""
        << ",\"af_mode\":\"" << toString(settings.autofocusMode) << "\""
        << ",\"af_range\":\"" << toString(settings.autofocusRange) << "\""
        << ",\"af_speed\":\"" << toString(settings.autofocusSpeed) << "\""
        << ",\"af_window_x\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowX
        << ",\"af_window_y\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowY
        << ",\"af_window_w\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowWidth
        << ",\"af_window_h\":" << std::fixed << std::setprecision(3) << settings.autofocusWindowHeight
        << "," << bufferSettingMembers();
    return out.str();
}

void closeOwnedPreviewFrame(PreviewFrameDescriptor *frame)
{
    if (!frame)
        return;

    // Only preview buffer registrations own duplicated DMABUF fds. Per-frame
    // preview markers reference libcamera-owned fds and must never close them.
    if (!frame->registration)
        return;

    const int primaryFd = frame->fd;
    if (primaryFd >= 0) {
        ::close(primaryFd);
        frame->fd = -1;
    }

    for (int &planeFd : frame->planeFds) {
        if (planeFd >= 0 && planeFd != primaryFd)
            ::close(planeFd);
        planeFd = -1;
    }
}

PreviewFrameDescriptor duplicatePreviewFrameDescriptor(const PreviewFrameDescriptor &frame)
{
    PreviewFrameDescriptor duplicate = frame;
    duplicate.fd = -1;
    for (int &planeFd : duplicate.planeFds)
        planeFd = -1;

    if (frame.fd >= 0) {
        duplicate.fd = ::dup(frame.fd);
        if (duplicate.fd < 0) {
            closeOwnedPreviewFrame(&duplicate);
            return PreviewFrameDescriptor{};
        }
    }

    for (int i = 0; i < duplicate.planeCount && i < 3; ++i) {
        if (frame.planeFds[i] < 0)
            continue;

        if (frame.fd >= 0 && frame.planeFds[i] == frame.fd) {
            if (duplicate.fd < 0) {
                closeOwnedPreviewFrame(&duplicate);
                return PreviewFrameDescriptor{};
            }
            duplicate.planeFds[i] = duplicate.fd;
            continue;
        }

        duplicate.planeFds[i] = ::dup(frame.planeFds[i]);
        if (duplicate.planeFds[i] < 0) {
            closeOwnedPreviewFrame(&duplicate);
            return PreviewFrameDescriptor{};
        }
    }

    return duplicate;
}

std::string jsonNumber(double value, int precision = 1)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(precision) << value;
    return out.str();
}

std::string jsonNumberOrNull(const std::optional<double> &value, int precision = 1)
{
    if (!value.has_value())
        return "null";
    return jsonNumber(value.value(), precision);
}

std::string jsonStringArray(const std::vector<std::string> &values)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0)
            out << ',';
        out << '"' << escapeJson(values[i]) << '"';
    }
    out << ']';
    return out.str();
}

std::string jsonNumberArray(const std::vector<double> &values)
{
    std::ostringstream out;
    out << '[' << std::setprecision(10);
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0)
            out << ',';
        out << values[i];
    }
    out << ']';
    return out.str();
}

std::optional<long long> readLongLongFile(const std::filesystem::path &path)
{
    std::ifstream input(path);
    long long value = 0;
    if (!(input >> value))
        return std::nullopt;
    return value;
}

std::filesystem::path nearestExistingPath(std::filesystem::path path)
{
    std::error_code ec;
    while (!path.empty() && !std::filesystem::exists(path, ec))
        path = path.parent_path();
    return path;
}

std::string trimAscii(std::string value)
{
    const auto notSpace = [](unsigned char ch) {
        return !std::isspace(ch);
    };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    return value;
}

std::string lowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::filesystem::path sharedUiSettingsPath()
{
    if (const char *xdgConfig = std::getenv("XDG_CONFIG_HOME"); xdgConfig && *xdgConfig)
        return std::filesystem::path(xdgConfig) / "CinePi" / "UI.conf";
    if (const char *home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".config" / "CinePi" / "UI.conf";
    return std::filesystem::temp_directory_path() / "CinePi-UI.conf";
}

bool parseUiSettingsBool(const std::string &value, bool fallback)
{
    const std::string normalized = trimAscii(value);
    if (normalized == "true" || normalized == "1")
        return true;
    if (normalized == "false" || normalized == "0")
        return false;
    return fallback;
}

std::string toLowerAsciiCopy(std::string value);

std::string normalizeUiOrientationValue(const std::string &value)
{
    if (value == "Left Side" || value == "Right Side" || value == "Upside Down")
        return value;
    if (value == "Left")
        return "Right Side";
    if (value == "Right")
        return "Left Side";
    return "Landscape";
}

std::string normalizeExternalMonitorOrientationValue(const std::string &value)
{
    if (value == "Landscape" || value == "Upside Down")
        return value;
    return "Landscape";
}

std::string normalizeTimecodeModeValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "rec run" || normalized == "rec_run")
        return "Rec Run";
    return "Free Run";
}

std::string normalizeCameraControlsModeValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    return normalized == "dark" ? "Dark" : "Light";
}

AutofocusMode autofocusModeFromCommandValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "manual")
        return AutofocusMode::Manual;
    if (normalized == "auto")
        return AutofocusMode::Auto;
    return AutofocusMode::Continuous;
}

AutofocusRange autofocusRangeFromCommandValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "macro")
        return AutofocusRange::Macro;
    if (normalized == "full")
        return AutofocusRange::Full;
    return AutofocusRange::Normal;
}

AutofocusSpeed autofocusSpeedFromCommandValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "fast")
        return AutofocusSpeed::Fast;
    return AutofocusSpeed::Normal;
}

std::string normalizePhotoTimerValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed == "2s" || trimmed == "5s" || trimmed == "10s" || trimmed == "15s" ||
        trimmed == "20s" || trimmed == "25s" || trimmed == "30s") {
        return trimmed;
    }
    return "Off";
}

std::string normalizePhotoBurstValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed == "3 Shots" || trimmed == "5 Shots" || trimmed == "10 Shots")
        return trimmed;
    return "Single";
}

unsigned photoBurstCountFromValue(const std::string &value)
{
    return value == "3 Shots" ? 3 : value == "5 Shots" ? 5 : value == "10 Shots" ? 10 : 1;
}

std::string normalizePhotoFormatValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    const std::string normalized = toLowerAsciiCopy(trimmed);
    if (normalized == "jpg" || normalized == "jpeg")
        return "JPEG";
    if (normalized == "png")
        return "PNG";
    if (normalized == "tif" || normalized == "tiff")
        return "TIFF";
    if (normalized == "dng+jpeg" || normalized == "dng + jpeg" ||
        normalized == "dng_jpeg" || normalized == "dng-jpeg") {
        return "DNG + JPEG";
    }
    if (normalized == "dng+png" || normalized == "dng + png" ||
        normalized == "dng_png" || normalized == "dng-png") {
        return "DNG + PNG";
    }
    if (normalized == "dng+tif" || normalized == "dng + tif" ||
        normalized == "dng_tif" || normalized == "dng-tif" ||
        normalized == "dng+tiff" || normalized == "dng + tiff" ||
        normalized == "dng_tiff" || normalized == "dng-tiff") {
        return "DNG + TIFF";
    }
    return "DNG";
}

std::string normalizePhotoTimelapseValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    const std::string normalized = toLowerAsciiCopy(trimmed);
    if (normalized.empty() ||
        normalized == "off" ||
        normalized == "none" ||
        normalized == "disabled") {
        return "Off";
    }

    const bool minutes = normalized.back() == 'm';
    const bool hasUnit = minutes || normalized.back() == 's';
    const std::string digits = hasUnit ? normalized.substr(0, normalized.size() - 1) : normalized;
    const auto dot = digits.find('.');
    if (digits.empty() || (dot != std::string::npos && (minutes || dot + 2 != digits.size())))
        return "Off";
    std::string wholeDigits = digits;
    if (dot != std::string::npos)
        wholeDigits.erase(dot, 1);
    if (wholeDigits.empty() || !std::all_of(wholeDigits.begin(), wholeDigits.end(), [](unsigned char ch) { return std::isdigit(ch); }))
        return "Off";
    uint32_t tenths = 0;
    try {
        const auto parsed = std::stoull(wholeDigits);
        const auto limit = minutes ? 1440u : (dot == std::string::npos ? 86400u : 864000u);
        if (parsed < 1 || parsed > limit)
            return "Off";
        tenths = static_cast<uint32_t>(parsed) * (minutes ? 600u : (dot == std::string::npos ? 10u : 1u));
    } catch (...) {
        return "Off";
    }

    if ((minutes || tenths >= 1200) && tenths % 600 == 0)
        return std::to_string(tenths / 600) + "m";
    return std::to_string(tenths / 10) + (tenths % 10 ? "." + std::to_string(tenths % 10) : "") + "s";
}

double photoTimelapseSecondsFromValue(const std::string &value)
{
    const std::string normalized = normalizePhotoTimelapseValue(value);
    if (normalized == "Off")
        return 0;

    const double amount = std::stod(normalized.substr(0, normalized.size() - 1));
    return normalized.back() == 'm' ? amount * 60 : amount;
}

bool photoFormatIsTimelapseSafeValue(const std::string &value)
{
    const std::string normalized = normalizePhotoFormatValue(value);
    return normalized == "DNG" ||
           normalized == "JPEG" ||
           normalized == "PNG" ||
           normalized == "TIFF";
}

PhotoCaptureFormat photoCaptureFormatFromValue(const std::string &value)
{
    const std::string normalized = normalizePhotoFormatValue(value);
    if (normalized == "JPEG")
        return PhotoCaptureFormat::Jpeg;
    if (normalized == "PNG")
        return PhotoCaptureFormat::Png;
    if (normalized == "TIFF")
        return PhotoCaptureFormat::Tiff;
    if (normalized == "DNG + JPEG")
        return PhotoCaptureFormat::DngJpeg;
    if (normalized == "DNG + PNG")
        return PhotoCaptureFormat::DngPng;
    if (normalized == "DNG + TIFF")
        return PhotoCaptureFormat::DngTiff;
    return PhotoCaptureFormat::Dng;
}

std::string normalizeBatteryCapacityValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed == "Custom")
        return trimmed;

    std::string digits;
    for (const char ch : trimmed) {
        if (std::isdigit(static_cast<unsigned char>(ch)))
            digits.push_back(ch);
    }

    if (!digits.empty()) {
        try {
            const int wh = std::clamp(std::stoi(digits), 10, 500);
            return std::to_string(wh) + "Wh";
        } catch (const std::exception &) {
            return "150Wh";
        }
    }

    return "150Wh";
}

std::string normalizeBatteryTypeValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "np-f" || normalized == "npf" || normalized == "sony np-f")
        return "NP-F";
    if (normalized == "lp-e6" || normalized == "lpe6" || normalized == "canon lp-e6")
        return "LP-E6";
    if (normalized == "usb-c / dc" || normalized == "usb-c" || normalized == "dc" ||
        normalized == "dc input" || normalized == "external")
        return "USB-C / DC";
    if (normalized == "custom")
        return "Custom";
    return "V-Mount";
}

double clampBatteryVoltageValue(double value, double fallback)
{
    if (!std::isfinite(value))
        return fallback;
    return std::clamp(value, 0.5, 60.0);
}

double batteryDefaultFullVoltage(const std::string &type)
{
    if (type == "NP-F" || type == "LP-E6")
        return 8.4;
    return 16.8;
}

double batteryDefaultEmptyVoltage(const std::string &type)
{
    if (type == "NP-F" || type == "LP-E6")
        return 6.0;
    return 13.2;
}

std::string defaultBatteryCapacityForType(const std::string &type)
{
    if (type == "NP-F")
        return "37Wh";
    if (type == "LP-E6")
        return "16Wh";
    if (type == "Custom" || type == "USB-C / DC")
        return "Custom";
    return "150Wh";
}

bool batteryCapacityFitsType(const std::string &type, const std::string &capacity)
{
    if (capacity == "Custom")
        return true;
    if (type == "NP-F")
        return capacity == "15Wh" || capacity == "24Wh" || capacity == "37Wh" || capacity == "50Wh";
    if (type == "LP-E6")
        return capacity == "13Wh" || capacity == "16Wh" || capacity == "20Wh";
    if (type == "USB-C / DC")
        return false;
    return capacity == "50Wh" || capacity == "95Wh" || capacity == "150Wh" || capacity == "190Wh";
}

std::string normalizedBatteryCapacityForType(const std::string &type, const std::string &capacity)
{
    const std::string normalized = normalizeBatteryCapacityValue(capacity);
    if (batteryCapacityFitsType(type, normalized))
        return normalized;
    return defaultBatteryCapacityForType(type);
}

std::string normalizeSleepModeValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed == "1 min" || trimmed == "2 min" || trimmed == "5 min" || trimmed == "10 min")
        return trimmed;
    return "Off";
}

std::string normalizeFocusPeakingColorValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "green")
        return "Green";
    if (normalized == "blue")
        return "Blue";
    if (normalized == "yellow")
        return "Yellow";
    if (normalized == "pink")
        return "Pink";
    return "Red";
}

std::string normalizeAnamorphicRatioValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed == "1.5x" || trimmed == "1.8x" || trimmed == "2.0x")
        return trimmed;
    return "1.33x";
}

std::string normalizeGuidesTypeValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed == "16:9" || trimmed == "2.39:1" || trimmed == "4:3" || trimmed == "1:1" ||
        trimmed == "Academy 1.37:1" || trimmed == "5:4" || trimmed == "9:16" || trimmed == "14:9") {
        return trimmed;
    }
    return "Thirds";
}

std::string normalizeCenterMarkerTypeValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "crosshair")
        return "Crosshair";
    return "Circle/Dot";
}

std::string normalizeExternalMonitorModeValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "assist feed")
        return "Assist Feed";
    return "Clean Feed";
}

std::string normalizeExternalMonitorInfoOverlayValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "off")
        return "Off";
    return "On";
}

std::string normalizeFalseColorModeLabel(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "skin tone")
        return "Skin Tone";
    if (normalized == "highlight priority")
        return "Highlight Priority";
    if (normalized == "shadow priority")
        return "Shadow Priority";
    return "Exposure Based";
}

int falseColorModeValueFromLabel(const std::string &value)
{
    const std::string normalized = normalizeFalseColorModeLabel(value);
    if (normalized == "Skin Tone")
        return 1;
    if (normalized == "Highlight Priority")
        return 2;
    if (normalized == "Shadow Priority")
        return 3;
    return 0;
}

const std::vector<std::string> &favoriteCandidateOrder()
{
    static const std::vector<std::string> kOrder = {
        "externalMonitor",
        "lutPreview",
        "focusPeaking",
        "zebra",
        "falseColor",
        "guides",
        "centerMarker",
        "greyscale",
        "anamorphicDesqueeze",
        "stillMode",
        "format",
        "timecode",
        "audioOptions",
        "levels",
        "battery",
        "batteryInfo",
        "autoPowerOff",
        "cameraStandby",
        "uiOrientation",
        "dateTime",
        "media",
        "mediaSpeed",
        "thermal",
        "powerActions",
        "wifiToggle",
        "currentNetwork",
        "availableNetworks",
        "camera",
        "sbc",
        "systemInfo",
        "systemDrive",
    };
    return kOrder;
}

bool isFavoriteCandidateId(const std::string &value)
{
    const auto &candidates = favoriteCandidateOrder();
    return std::find(candidates.begin(), candidates.end(), value) != candidates.end();
}

std::vector<std::string> splitSimpleListValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed.empty())
        return {};

    const char delimiter = trimmed.find('|') != std::string::npos ? '|' : ',';
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= trimmed.size()) {
        const size_t end = trimmed.find(delimiter, start);
        std::string entry = trimAscii(trimmed.substr(start, end == std::string::npos ? std::string::npos : (end - start)));
        if (!entry.empty() && entry.size() >= 2 && entry.front() == '"' && entry.back() == '"')
            entry = trimAscii(entry.substr(1, entry.size() - 2));
        if (!entry.empty())
            out.push_back(entry);
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return out;
}

std::vector<std::string> normalizeFavoritesOrderList(const std::vector<std::string> &values)
{
    std::vector<std::string> out;
    out.reserve(values.size());
    for (const std::string &value : values) {
        const std::string trimmed = trimAscii(value);
        if (!isFavoriteCandidateId(trimmed))
            continue;
        if (std::find(out.begin(), out.end(), trimmed) == out.end())
            out.push_back(trimmed);
    }
    return out;
}

std::vector<std::string> parseFavoritesOrderValue(const std::string &value)
{
    return normalizeFavoritesOrderList(splitSimpleListValue(value));
}

std::string encodeSimpleListValue(const std::vector<std::string> &values)
{
    std::ostringstream out;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0)
            out << ", ";
        out << values[i];
    }
    return out.str();
}

std::string normalizeRecordingFormatValue(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "mlv")
        return "mlv";
    if (normalized == "h264" || normalized == "h.264" || normalized == "mp4")
        return "h264";
    if (normalized == "lossydng" || normalized == "lossy_dng" ||
        normalized == "cdng 3:1" || normalized == "cdng 3to1" || normalized == "cdng3to1" ||
        normalized == "cinemadng 3:1" || normalized == "cinemadng 3to1" ||
        normalized == "cdng 5:1" || normalized == "cdng 5to1" || normalized == "cdng5to1")
        return "lossydng";
    if (normalized == "cinemadng 5:1" || normalized == "cinemadng 5to1")
        return "lossydng";
    if (normalized == "prores" || normalized == "prores 422" || normalized == "prores hq" ||
        normalized == "prores lt" || normalized == "prores proxy")
        return "prores";
    if (normalized == "cdng" || normalized == "cinemadng" || normalized == "cinema dng" || normalized == "dng")
        return "cdng";
    return {};
}

RecordingFormat recordingFormatFromNormalizedValue(const std::string &normalized)
{
    if (normalized == "mlv")
        return RecordingFormat::Mlv;
    if (normalized == "h264")
        return RecordingFormat::H264;
    if (normalized == "lossydng")
        return RecordingFormat::LossyDng;
    if (normalized == "prores")
        return RecordingFormat::Prores;
    return RecordingFormat::Cdng;
}

LossyDngRatio lossyDngRatioFromString(const std::string &value)
{
    const std::string normalized = toLowerAsciiCopy(trimAscii(value));
    if (normalized == "5" || normalized == "5:1" || normalized == "5to1" ||
        normalized == "r5" || normalized == "cdng 5:1" || normalized == "cdng 5to1")
        return LossyDngRatio::R5;
    return LossyDngRatio::R3;
}

uint32_t parseRawBitDepthValue(const std::string &value)
{
    std::string digits;
    for (const char ch : value) {
        if (std::isdigit(static_cast<unsigned char>(ch)))
            digits.push_back(ch);
    }
    if (digits == "8")
        return 8u;
    if (digits == "16")
        return 16u;
    return digits == "10" ? 10u : 12u;
}

std::string formatRawBitDepthValue(uint32_t value)
{
    if (value == 8)
        return "8-bit";
    if (value == 16)
        return "16-bit";
    return value == 10 ? "10-bit" : "12-bit";
}

bool isAutoValue(const std::string &value)
{
    return toLowerAsciiCopy(trimAscii(value)) == "auto";
}

std::optional<double> parseDoubleValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed.empty())
        return std::nullopt;

    try {
        size_t parsed = 0;
        const double parsedValue = std::stod(trimmed, &parsed);
        if (parsed != trimmed.size())
            return std::nullopt;
        return parsedValue;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::optional<long long> parseIntegerValue(const std::string &value)
{
    const std::string trimmed = trimAscii(value);
    if (trimmed.empty())
        return std::nullopt;

    try {
        size_t parsed = 0;
        const long long parsedValue = std::stoll(trimmed, &parsed);
        if (parsed != trimmed.size())
            return std::nullopt;
        return parsedValue;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::string compactNumber(double value)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << value;
    std::string text = out.str();
    while (!text.empty() && text.back() == '0')
        text.pop_back();
    if (!text.empty() && text.back() == '.')
        text.pop_back();
    return text.empty() ? "0" : text;
}

double snapToNearestPreset(double value,
                           const double *presets,
                           size_t presetCount,
                           double tolerance)
{
    double closest = value;
    double smallestDelta = tolerance;
    for (size_t i = 0; i < presetCount; ++i) {
        const double delta = std::fabs(value - presets[i]);
        if (delta <= smallestDelta) {
            smallestDelta = delta;
            closest = presets[i];
        }
    }
    return closest;
}

double normalizedShutterAngleForPreset(double value)
{
    static const double kAnglePresets[] = {
        11.25, 15.0, 22.5, 30.0, 37.5, 45.0, 60.0, 72.0, 75.0, 90.0,
        108.0, 120.0, 144.0, 150.0, 172.8, 180.0, 216.0, 270.0, 324.0, 360.0
    };
    return snapToNearestPreset(value,
                               kAnglePresets,
                               sizeof(kAnglePresets) / sizeof(kAnglePresets[0]),
                               0.05);
}

double normalizedShutterSpeedForPreset(double value)
{
    static const double kSpeedPresets[] = {
        24.0, 30.0, 40.0, 48.0, 50.0, 60.0, 80.0, 100.0,
        125.0, 160.0, 200.0, 250.0, 320.0, 500.0, 1000.0
    };
    return snapToNearestPreset(value,
                               kSpeedPresets,
                               sizeof(kSpeedPresets) / sizeof(kSpeedPresets[0]),
                               0.05);
}

std::string formatPresetFps(double fps)
{
    std::ostringstream out;
    out << std::fixed << std::setprecision(3) << fps;
    return out.str();
}

std::string formatPresetIso(uint32_t iso)
{
    return std::to_string(iso);
}

std::string formatPresetWhiteBalance(uint32_t kelvin, bool whiteBalanceAuto)
{
    if (whiteBalanceAuto)
        return "Auto";
    return std::to_string(kelvin) + "K";
}

std::string formatPresetShutterAngle(uint32_t shutterUs, double fps, bool shutterAuto)
{
    if (shutterAuto)
        return "Auto";

    const double safeFps = fps > 0.0 ? fps : 24.0;
    const double angle = (static_cast<double>(shutterUs) * safeFps * 360.0) / 1000000.0;
    return compactNumber(normalizedShutterAngleForPreset(angle)) + "\xC2\xB0";
}

std::string formatPresetShutterSpeed(uint32_t shutterUs, bool shutterAuto)
{
    if (shutterAuto)
        return "Auto";

    const double denominator = 1000000.0 / std::max(1u, shutterUs);
    if (shutterUs >= 1'000'000)
        return compactNumber(shutterUs / 1000000.0) + "s";
    return "1/" + compactNumber(normalizedShutterSpeedForPreset(denominator));
}

std::string formatPresetResolution(uint32_t width, uint32_t height)
{
    return std::to_string(width) + "x" + std::to_string(height);
}

enum class PcfSettingStepMode {
    Cycle,
    Up,
    Down
};

std::optional<PcfSettingStepMode> pcfSettingStepMode(const std::string &action,
                                                     const std::string &baseAction)
{
    if (action == baseAction)
        return PcfSettingStepMode::Cycle;
    if (action == baseAction + "_up")
        return PcfSettingStepMode::Up;
    if (action == baseAction + "_down")
        return PcfSettingStepMode::Down;
    return std::nullopt;
}

size_t nearestPcfPresetIndex(const std::vector<double> &values, double currentValue)
{
    if (values.empty())
        return 0;

    size_t bestIndex = 0;
    double bestDelta = std::numeric_limits<double>::max();
    for (size_t i = 0; i < values.size(); ++i) {
        const double delta = std::fabs(values[i] - currentValue);
        if (delta < bestDelta) {
            bestDelta = delta;
            bestIndex = i;
        }
    }
    return bestIndex;
}

size_t nextPcfPresetIndex(size_t currentIndex, size_t count, PcfSettingStepMode mode)
{
    if (count == 0)
        return 0;

    currentIndex = std::min(currentIndex, count - 1);
    switch (mode) {
    case PcfSettingStepMode::Cycle:
        return (currentIndex + 1) % count;
    case PcfSettingStepMode::Up:
        return std::min(currentIndex + 1, count - 1);
    case PcfSettingStepMode::Down:
        return currentIndex == 0 ? 0 : currentIndex - 1;
    }
    return currentIndex;
}

// T33 (request 24): a list works on any sensor. The values up to the mode's ceiling are
// selectable, and the ceiling itself is added when a value lies above it (cap 0 = none).
std::vector<double> selectableValueSteps(const std::vector<double> &steps, double cap)
{
    if (!(cap > 0.0))
        return steps;
    std::vector<double> selectable;
    bool above = false;
    for (double value : steps) {
        if (value <= cap + 0.0005)
            selectable.push_back(value);
        else
            above = true;
    }
    if ((above || selectable.empty()) && (selectable.empty() || std::abs(selectable.back() - cap) > 0.0005))
        selectable.push_back(cap);
    return selectable;
}

// Lamps on AC flicker at twice the mains frequency, so an exposure of k / (2 x mains) sees whole
// flicker cycles: angle = 360 x fps x k / (2 x mains), k = 1, 2, ... up to 360 degrees. 25 fps on
// 50 Hz: 90, 180, 270, 360. (Cinemate's two versions use 1 / mains or hz / (fps x k); both are off.)
std::vector<double> flickerFreeShutterAngles(double fps, int mainsHz)
{
    std::vector<double> angles;
    if (!(fps > 0.0) || mainsHz <= 0)
        return angles;
    for (int k = 1; k <= 400; ++k) {
        const double angle = 360.0 * fps * k / (2.0 * mainsHz);
        if (angle > 360.0005)
            break;
        angles.push_back(std::round(angle * 10.0) / 10.0);
    }
    return angles;
}

// Free stepping (T33): move by the increment between the list's ends instead of through it.
double freeStepValue(double current, double increment, const std::vector<double> &steps, PcfSettingStepMode mode)
{
    const double low = steps.empty() ? current : steps.front();
    const double high = steps.empty() ? current : steps.back();
    double next = current;
    if (mode == PcfSettingStepMode::Down)
        next = current - increment;
    else if (mode == PcfSettingStepMode::Up)
        next = current + increment;
    else
        next = current + increment > high + 0.0005 ? low : current + increment;
    return std::clamp(next, low, high);
}

double maximumPcfFpsForSettings(const CaptureSettings &settings, const std::string &sensorName)
{
    const std::string sensor = lowerAscii(sensorName);
    const uint32_t width = settings.resolution.width;
    const uint32_t height = settings.resolution.height;

    if (sensor.find("imx577") != std::string::npos) {
        if (width == 1332 && height == 990)
            return 101.68;
        if ((width == 2028 && height == 1080) ||
            (width == 1928 && height == 1090) ||
            (width == 1920 && height == 1080))
            return 62.81;
        if (width == 2028 && height == 1520)
            return 45.19;
        if ((width == 4056 && height == 2160) ||
            (width == 3856 && height == 2180) ||
            (width == 3840 && height == 2160))
            return 16.39;
        if (width == 4056 && height == 3040)
            return 11.72;
    }

    if (sensor.find("imx477") != std::string::npos) {
        if (width == 1332 && height == 990)
            return 100.0;
        if (width == 2028 && height != 1520)
            return 60.0;
        if (width == 2028 && height == 1520)
            return 30.0;
        if ((width == 1928 && height == 1090) ||
            (width == 1920 && height == 1080))
            return 60.0;
        if (width == 4056 && height == 3040)
            return 24.0;
        if (width == 4056)
            return 30.0;
        if ((width == 3856 && height == 2180) ||
            (width == 3840 && height == 2160))
            return 30.0;
    }

    if (sensor.find("imx294") != std::string::npos) {
        if ((width == 3792 && height == 2824) ||
            (width == 3792 && height == 2528) ||
            (width == 3392 && height == 2824))
            return 34.70;
        if (width == 4176 && height == 2176)
            return 40.95;
        if ((width == 4096 && height == 2048) ||
            (width == 4096 && height == 1844) ||
            (width == 4096 && height == 1744) ||
            (width == 4096 && height == 1716) ||
            (width == 4096 && height == 1640) ||
            (width == 2048 && height == 1080) ||
            (width == 1920 && height == 1080))
            return 40.95;
        if ((width == 4144 && height == 2176) ||
            (width == 3872 && height == 2176))
            return width == 4144 ? 41.08 : 44.17;
    }

    if (sensor.find("imx585") != std::string::npos) {
        // Clear HDR 16-bit stops at 25, as in Core's tableMaximumFpsForResolution().
        if ((width == 3856 && height == 2180) ||
            (width == 3840 && height == 2160))
            return settings.clearHdr && settings.rawBitDepth == 16 ? 25.0 : 30.0;
        if ((width == 1928 && height == 1090) ||
            (width == 1920 && height == 1080))
            return 60.0;
    }

    return 60.0;
}

std::vector<double> builtInFpsSteps(const std::string &sensorName)
{
    const std::string sensor = lowerAscii(sensorName);
    if (sensor.find("imx585") != std::string::npos)      // the windowed modes run past 60 (cut at the mode's fps_max)
        return std::vector<double>{24.0, 25.0, 30.0, 50.0, 60.0, 100.0, 120.0};
    return sensor.find("imx477") != std::string::npos || sensor.find("imx577") != std::string::npos
        ? std::vector<double>{24.0, 25.0, 30.0, 50.0, 60.0, 100.0}
        : std::vector<double>{24.0, 25.0, 30.0, 50.0, 60.0};
}

// The operator's FPS list (or the built-in one) cut at the mode's ceiling: Core's fps_max, or the
// older per-sensor table when Core has none yet.
std::vector<double> availablePcfFpsOptions(const CaptureSettings &settings,
                                           const std::string &sensorName,
                                           const std::vector<double> &steps)
{
    const double maxFps = settings.fpsMax > 0.0 ? settings.fpsMax : maximumPcfFpsForSettings(settings, sensorName);
    return selectableValueSteps(steps.empty() ? builtInFpsSteps(sensorName) : steps, maxFps);
}

bool sameResolution(const Resolution &left, const Resolution &right)
{
    return left.width == right.width && left.height == right.height;
}

uint64_t resolutionDistance(const Resolution &left, const Resolution &right)
{
    const int64_t widthDelta = static_cast<int64_t>(left.width) - static_cast<int64_t>(right.width);
    const int64_t heightDelta = static_cast<int64_t>(left.height) - static_cast<int64_t>(right.height);
    return static_cast<uint64_t>(widthDelta * widthDelta + heightDelta * heightDelta);
}

// settings: the running mode, for the sensors whose sizes depend on it (the IMX283's bit depth and, in ProRes/H.264
// video, the single size Core allows).
std::vector<Resolution> availablePcfResolutionOptions(const std::string &sensorName, const CaptureSettings &settings)
{
    const std::string sensor = lowerAscii(sensorName);
    if (sensor.find("imx577") != std::string::npos) {
        return {
            { 1332, 990 },
            { 2028, 1080 },
            { 2028, 1520 },
            { 4056, 2160 },
            { 4056, 3040 },
        };
    }

    if (sensor.find("imx477") != std::string::npos) {
        return {
            { 1332, 990 },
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
        };
    }

    if (sensor.find("imx294") != std::string::npos) {
        return {
            { 4144, 2176 },
            { 4096, 2048 },
            { 4096, 1844 },
            { 4096, 1744 },
            { 4096, 1716 },
            { 4096, 1640 },
            { 2048, 1080 },
            { 1920, 1080 },
            { 4176, 2176 },
            { 3872, 2176 },
            { 3792, 2824 },
            { 3792, 2528 },
            { 3392, 2824 },
        };
    }

    if (sensor.find("imx283") != std::string::npos) {
        // Activated sensor modes set for this depth and format: those and the running size, in the picker's order.
        if (settings.resolutionOptionsActivated) {
            std::vector<Resolution> sizes;
            for (const ResolutionChoice &choice : settings.resolutionOptions)
                for (const auto &size : choice.sizes)
                    sizes.push_back(size.first);
            if (!sizes.empty())
                return sizes;
        }
        // ProRes and H.264 video read the 12-bit 2x2 binned readout, 2.7K (the sanitiser forces it): ProRes its
        // full 3:2 picture and the 16:9 crop, H.264 the 16:9 crop.
        if (!settings.photoModeEnabled && settings.recordingFormat == RecordingFormat::Prores)
            return { { 2736, 1824 }, { 2736, 1540 } };
        if (!settings.photoModeEnabled && settings.recordingFormat == RecordingFormat::H264)
            return { { 2736, 1540 } };
        if (settings.rawBitDepth == 10) {
            return {
                { 5472, 3648 },
                { 5472, 3076 },
                { 3840, 2160 },
            };
        }
        return {
            { 5472, 3648 },
            { 5472, 3080 },
            { 2736, 1824 },
            { 2736, 1540 },
            { 1824, 1216 },
            { 1820, 1024 },
        };
    }

    if (sensor.find("imx585") != std::string::npos) {
        return {
            { 1920, 1080 },
            { 3840, 2160 },
        };
    }

    return {
        { 1920, 1080 },
        { 3840, 2160 },
    };
}

size_t nearestPcfResolutionIndex(const std::vector<Resolution> &values,
                                 const Resolution &currentValue)
{
    if (values.empty())
        return 0;

    for (size_t i = 0; i < values.size(); ++i) {
        if (sameResolution(values[i], currentValue))
            return i;
    }

    size_t bestIndex = 0;
    uint64_t bestDelta = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < values.size(); ++i) {
        const uint64_t delta = resolutionDistance(values[i], currentValue);
        if (delta < bestDelta) {
            bestDelta = delta;
            bestIndex = i;
        }
    }
    return bestIndex;
}

std::vector<double> builtInIsoSteps()
{
    return {100.0, 200.0, 400.0, 800.0, 1600.0, 3200.0, 6400.0, 12800.0, 25600.0, 51200.0};
}

std::vector<double> builtInShutterAngleSteps()
{
    return {
        11.25, 15.0, 22.5, 30.0, 37.5, 45.0, 60.0, 72.0, 75.0, 90.0,
        108.0, 120.0, 144.0, 150.0, 172.8, 180.0, 216.0, 270.0, 324.0, 360.0
    };
}

std::vector<double> builtInWhiteBalanceSteps()
{
    return {
        2500.0, 2800.0, 3000.0, 3200.0, 3400.0, 3600.0, 4000.0, 4500.0,
        4800.0, 5000.0, 5200.0, 5400.0, 5600.0, 5800.0, 6000.0, 6500.0,
        7000.0, 7500.0, 8000.0
    };
}

// The operator's ISO list (or the built-in one) cut at Core's iso_max.
std::vector<double> pcfIsoOptions(const std::vector<double> &steps, uint32_t isoMax)
{
    return selectableValueSteps(steps.empty() ? builtInIsoSteps() : steps, static_cast<double>(isoMax));
}

// The operator's angles (or the built-in ones), with the flicker-free angles for this FPS merged
// in when flickerMainsHz is not 0.
std::vector<double> pcfShutterAngleOptions(const std::vector<double> &steps, double fps, int flickerMainsHz)
{
    std::vector<double> angles = steps.empty() ? builtInShutterAngleSteps() : steps;
    if (flickerMainsHz > 0) {
        const std::vector<double> added = flickerFreeShutterAngles(fps, flickerMainsHz);
        angles.insert(angles.end(), added.begin(), added.end());
        std::sort(angles.begin(), angles.end());
        angles.erase(std::unique(angles.begin(), angles.end(),
                                 [](double a, double b) { return std::abs(a - b) < 0.05; }), angles.end());
    }
    return angles;
}

std::vector<double> pcfShutterSpeedDenominatorOptions(bool longExposure = false, uint32_t maximumUs = 0)
{
    std::vector<double> options;
    if (longExposure) {
        options = {
            1.0 / 30.0, 1.0 / 25.0, 1.0 / 20.0, 1.0 / 15.0,
            1.0 / 10.0, 1.0 / 8.0, 1.0 / 6.0, 1.0 / 5.0,
            1.0 / 4.0, 1.0 / 3.0, 1.0 / 2.0, 1.0,
            2.0, 4.0, 8.0, 12.0, 15.0
        };
    }
    options.insert(options.end(), {
        24.0, 30.0, 40.0, 48.0, 50.0, 60.0, 80.0, 100.0,
        125.0, 160.0, 200.0, 250.0, 320.0, 500.0, 1000.0
    });
    if (maximumUs)
        std::erase_if(options, [maximumUs](double denominator) {
            return std::llround(1'000'000.0 / denominator) > maximumUs;
        });
    return options;
}

std::vector<double> pcfWhiteBalanceOptions(const std::vector<double> &steps)
{
    return steps.empty() ? builtInWhiteBalanceSteps() : steps;
}

bool parseResolutionText(const std::string &value, uint32_t *width, uint32_t *height)
{
    const std::string trimmed = trimAscii(value);
    const size_t xPos = trimmed.find('x');
    if (xPos == std::string::npos)
        return false;

    const auto parsedWidth = parseIntegerValue(trimmed.substr(0, xPos));
    const auto parsedHeight = parseIntegerValue(trimmed.substr(xPos + 1));
    if (!parsedWidth || !parsedHeight || *parsedWidth <= 0 || *parsedHeight <= 0)
        return false;

    if (width)
        *width = static_cast<uint32_t>(*parsedWidth);
    if (height)
        *height = static_cast<uint32_t>(*parsedHeight);
    return true;
}

std::vector<std::string_view> prefixViews(const std::vector<std::string> &prefixes)
{
    return std::vector<std::string_view>(prefixes.begin(), prefixes.end());
}

std::optional<std::string> hardwareActionSuffix(const std::string &action,
                                                const std::vector<std::string> &prefixes)
{
    return hardware::actions::suffixAfter(action, prefixViews(prefixes));
}

std::optional<double> parseHardwareActionNumber(const std::string &action,
                                                const std::vector<std::string> &prefixes)
{
    return hardware::actions::numberAfter(action, prefixViews(prefixes));
}

std::optional<Resolution> parseHardwareActionResolution(const std::string &action)
{
    auto suffix = hardwareActionSuffix(action, { "resolution", "res" });
    if (!suffix)
        return std::nullopt;

    std::string value = *suffix;
    std::replace(value.begin(), value.end(), '*', 'x');
    if (value.find('x') == std::string::npos) {
        if (const size_t underscore = value.find('_'); underscore != std::string::npos)
            value[underscore] = 'x';
    }

    uint32_t width = 0;
    uint32_t height = 0;
    if (!parseResolutionText(value, &width, &height))
        return std::nullopt;
    return Resolution{width, height};
}

std::optional<double> parseHardwareActionShutterSpeedDenominator(const std::string &action,
                                                                 const std::vector<std::string> &prefixes)
{
    auto suffix = hardwareActionSuffix(action, prefixes);
    if (!suffix)
        return std::nullopt;

    std::string value = *suffix;
    if (value.rfind("1/", 0) == 0)
        value = value.substr(2);
    else if (value.rfind("1_", 0) == 0)
        value = value.substr(2);
    std::replace(value.begin(), value.end(), '_', '.');
    return parseDoubleValue(value);
}

std::optional<uint32_t> parseHardwareActionShutterSeconds(const std::string &action)
{
    if (action.empty() || action.back() != 's')
        return std::nullopt;
    auto suffix = hardwareActionSuffix(action, {
        "shutter_seconds", "shutterseconds", "shutter_speed", "shutterspeed", "shutter_s", "shutter"
    });
    if (!suffix)
        return std::nullopt;
    suffix->pop_back();
    // Hardware action normalization turns decimal points into underscores.
    std::replace(suffix->begin(), suffix->end(), '_', '.');
    const auto seconds = parseDoubleValue(*suffix);
    if (!seconds || !std::isfinite(*seconds) || *seconds <= 0.0 || *seconds > 30.0)
        return std::nullopt;
    return static_cast<uint32_t>(std::max(1.0, std::round(*seconds * 1000000.0)));
}

std::string currentUtcIsoTimestamp()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
    std::tm utcTm{};
#if defined(_WIN32)
    gmtime_s(&utcTm, &nowTime);
#else
    gmtime_r(&nowTime, &utcTm);
#endif
    char buffer[32]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utcTm) == 0)
        return {};
    return buffer;
}

std::filesystem::path allocateSoundRecordingFolder(const std::string &mediaRoot)
{
    const std::filesystem::path audioRoot = std::filesystem::path(mediaRoot) / "Audio";
    std::error_code ec;
    std::filesystem::create_directories(audioRoot, ec);
    if (ec)
        throw std::runtime_error("Could not create audio folder: " + ec.message());

    const std::time_t now = std::time(nullptr);
    std::tm localTime{};
#if defined(_WIN32)
    localtime_s(&localTime, &now);
#else
    localtime_r(&now, &localTime);
#endif

    std::ostringstream prefix;
    prefix << "Audio_" << std::put_time(&localTime, "%y-%m-%d");

    for (uint32_t index = 1; index <= 9999; ++index) {
        std::ostringstream folderName;
        folderName << prefix.str() << "_C"
                   << std::setw(4) << std::setfill('0') << index;

        const std::filesystem::path folder = audioRoot / folderName.str();
        if (std::filesystem::exists(folder, ec)) {
            ec.clear();
            continue;
        }

        std::filesystem::create_directories(folder, ec);
        if (!ec)
            return folder;

        throw std::runtime_error("Could not create audio recording folder: " + ec.message());
    }

    throw std::runtime_error("Could not allocate a unique audio recording folder.");
}

std::string shellQuote(const std::string &value)
{
    std::string quoted = "'";
    for (const char ch : value) {
        if (ch == '\'')
            quoted += "'\"'\"'";
        else
            quoted.push_back(ch);
    }
    quoted.push_back('\'');
    return quoted;
}

struct ShellCommandResult
{
    int exitCode = -1;
    std::string output;
};

ShellCommandResult runShellCommandCapture(const std::string &command)
{
    ShellCommandResult result;
    const std::string fullCommand = command + " 2>&1";
    FILE *pipe = ::popen(fullCommand.c_str(), "r");
    if (!pipe) {
        result.output = "Could not start shell command.";
        return result;
    }

    std::array<char, 4096> buffer{};
    while (true) {
        const size_t bytesRead = std::fread(buffer.data(), 1, buffer.size(), pipe);
        if (bytesRead > 0)
            result.output.append(buffer.data(), bytesRead);
        if (bytesRead < buffer.size()) {
            if (std::feof(pipe))
                break;
            if (std::ferror(pipe))
                break;
        }
    }

    const int status = ::pclose(pipe);
    if (WIFEXITED(status))
        result.exitCode = WEXITSTATUS(status);
    result.output = trimAscii(result.output);
    return result;
}

bool runShellCommand(const std::string &command, std::string *errorMessage)
{
    const ShellCommandResult result = runShellCommandCapture(command);
    if (result.exitCode == 0)
        return true;
    if (errorMessage)
        *errorMessage = result.output.empty() ? "Command failed." : result.output;
    return false;
}

ShellCommandResult standbyUsbPower(const char *action)
{
    // Fixed executable and arguments only; never accept paths from WebUI/config.
    return runShellCommandCapture(std::string("/usr/bin/timeout 6s /usr/bin/sudo -n /usr/local/libexec/apertar-standby-usb ") + action);
}

ShellCommandResult standbyLowPower(const char *action)
{
    return runShellCommandCapture(std::string("/usr/bin/timeout 8s /usr/bin/sudo -n /usr/local/libexec/apertar-standby-low-power ") + action);
}

std::string readTextFileRaw(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open())
        return {};
    return std::string((std::istreambuf_iterator<char>(input)),
                       std::istreambuf_iterator<char>());
}

bool writeTextFileRaw(const std::filesystem::path &path, const std::string &text)
{
    std::ofstream output(path, std::ios::trunc | std::ios::binary);
    if (!output.is_open())
        return false;
    output << text;
    output.flush();
    return output.good();
}

std::vector<std::string> splitWhitespace(const std::string &value)
{
    std::istringstream input(value);
    std::vector<std::string> parts;
    std::string part;
    while (input >> part)
        parts.push_back(part);
    return parts;
}

struct SharedUiSettingsSnapshot
{
    bool focusPeakingEnabled = false;
    double focusPeakingThreshold = 0.04;
    std::string focusPeakingColor = "Red";
    bool zebraEnabled = false;
    double zebraThreshold = 0.70;
    bool anamorphicDesqueezeEnabled = false;
    std::string anamorphicRatio = "1.33x";
    bool falseColorEnabled = false;
    int falseColorMode = 0;
    bool lutPreviewEnabled = false;
    std::string lutPreviewFile;
    bool guidesEnabled = true;
    std::string guidesType = "Thirds";
    int guidesThickness = 1;
    bool centerMarkerEnabled = true;
    std::string centerMarkerType = "Circle/Dot";
    bool grayscaleEnabled = false;
    bool smpteEnabled = false;
    bool externalMonitorEnabled = false;
    std::string externalMonitorMode = "Clean Feed";
    bool dualSensorEnabled = false;   // the Dual Sensor card's switch: off = CAM0 only, two cameras configured or not
    std::string previewSource = "Both";
    std::string hdmi1Source = apertar::dualsettings::kHdmi1SourceDefault;   // HDMI 1's view while dual sensor is on
    int previewWipe = apertar::dualsettings::kPreviewWipeDefault;           // 0..100: the camera underneath shows over the first w %
    bool previewStack = false;                                              // both cameras full frame, the top one at previewOpacity
    int previewOpacity = apertar::dualsettings::kPreviewOpacityDefault;     // 0..100, while stacked
    std::string previewWipeDirection = "Horizontal";                        // Horizontal (edge moves left to right) or Vertical
    std::string recordCameras = "Both";
    std::string cam1Settings = apertar::dualsettings::kCam1SettingsDefault;
    std::string cam1Mode = "Closest to Cam 0";
    std::string externalMonitorInfoOverlay = "On";
    std::string externalMonitorOrientation = "Landscape";
    std::string timecodeMode = "Rec Run";   // screens: Clip; the files keep Time of Day (CaptureSettings default)
    bool fileTimecodeSeparate = true;    // the screens' and the files' timecode are set apart from the start
    bool photoModeEnabled = false;
    bool photoLongExposureEnabled = false;
    bool photoBracketingEnabled = false;
    double photoBracketingEv = 1.0;
    std::string photoTimer = "Off";
    std::string photoBurst = "Single";
    std::string photoFormat = "DNG";
    std::string photoTimelapse = "Off";
    std::string uiOrientation = "Landscape";
    double cameraControlsOpacity = 1.0;
    std::string cameraControlsMode = "Light";
    bool dateTimeOverlayEnabled = false;
    // Recording indicators next to REC (touch screen, HDMI, WebUI).
    bool recordingFrameEnabled = false;
    bool frameBufferBarEnabled = false;
    bool recordingRedTimecodeEnabled = true;
    bool audioRecordedOutlineEnabled = false;
    // WebUI camera view: a tap on the picture starts and stops recording, REC is hidden.
    bool cameraViewTapRecordEnabled = false;
    bool recordAudioEnabled = true;
    bool soundRecorderEnabled = false;
    bool recordGyroEnabled = false;
    bool liveAudioMonitoringEnabled = true;
    bool audioMeterEnabled = false;
    std::string audioInputDevice;
    std::string audioOutputDevice;
    std::string audioSampleFormat = "auto";
    int audioSampleRate = 0;
    std::string audioChannels = "auto";
    int inputVolume = 60;
    int headphoneVolume = 55;
    std::string batteryType = "V-Mount";
    std::string batteryCapacity = "150Wh";
    int customBatteryWh = 150;
    double customBatteryFullVoltage = 16.8;
    double customBatteryEmptyVoltage = 13.2;
    std::string sleepMode = "Off";
    int standbyTimeoutSeconds = 0;
    bool standbyUsbPowerOff = false;
    std::vector<std::string> favoritesOrder;
    std::string hotspotSsid = "Apertar";          // the touch UI's defaults (WifiBridge.cpp)
    std::string hotspotPassword = "apertarcam";
    // T33: the operator's value lists (empty = the built-in list), free stepping on the
    // hardware controls, and flicker-free shutter angles for the local mains frequency.
    std::vector<double> isoSteps;
    std::vector<double> shutterAngleSteps;
    std::vector<double> fpsSteps;
    std::vector<double> wbSteps;
    bool isoFree = false;
    double isoFreeIncrement = 100.0;
    bool shutterAngleFree = false;
    double shutterAngleFreeIncrement = 1.0;
    bool fpsFree = false;
    double fpsFreeIncrement = 1.0;
    bool wbFree = false;
    double wbFreeIncrement = 100.0;
    bool flickerFreeShutterAngles = false;
    int mainsHz = 50;
};

// A value list from UI.conf ("100, 200, 400"): numbers in [low, high], sorted, without duplicates.
std::vector<double> parseValueStepsList(const std::string &value, double low, double high)
{
    std::vector<double> steps;
    for (const std::string &entry : splitSimpleListValue(value)) {
        if (const auto parsed = parseDoubleValue(entry); parsed && std::isfinite(*parsed) && *parsed >= low && *parsed <= high)
            steps.push_back(*parsed);
    }
    std::sort(steps.begin(), steps.end());
    steps.erase(std::unique(steps.begin(), steps.end(),
                            [](double a, double b) { return std::abs(a - b) < 0.0005; }), steps.end());
    return steps;
}

// The T33 fields of the state's ui object (also the set_value_steps reply): each list as the
// operator set it, or the built-in list, with its free stepping and the flicker-free settings.
std::string valueStepsJson(const SharedUiSettingsSnapshot &ui, const std::string &sensorName)
{
    std::ostringstream out;
    out << "\"iso_steps\":" << jsonNumberArray(ui.isoSteps.empty() ? builtInIsoSteps() : ui.isoSteps)
        << ",\"shutter_angle_steps\":" << jsonNumberArray(ui.shutterAngleSteps.empty() ? builtInShutterAngleSteps() : ui.shutterAngleSteps)
        << ",\"fps_steps\":" << jsonNumberArray(ui.fpsSteps.empty() ? builtInFpsSteps(sensorName) : ui.fpsSteps)
        << ",\"wb_steps\":" << jsonNumberArray(ui.wbSteps.empty() ? builtInWhiteBalanceSteps() : ui.wbSteps)
        << ",\"iso_free\":" << (ui.isoFree ? "true" : "false")
        << ",\"iso_free_increment\":" << compactNumber(ui.isoFreeIncrement)
        << ",\"shutter_angle_free\":" << (ui.shutterAngleFree ? "true" : "false")
        << ",\"shutter_angle_free_increment\":" << compactNumber(ui.shutterAngleFreeIncrement)
        << ",\"fps_free\":" << (ui.fpsFree ? "true" : "false")
        << ",\"fps_free_increment\":" << compactNumber(ui.fpsFreeIncrement)
        << ",\"wb_free\":" << (ui.wbFree ? "true" : "false")
        << ",\"wb_free_increment\":" << compactNumber(ui.wbFreeIncrement)
        << ",\"flicker_free_shutter_angles\":" << (ui.flickerFreeShutterAngles ? "true" : "false")
        << ",\"mains_hz\":" << ui.mainsHz;
    return out.str();
}

SharedUiSettingsSnapshot readSharedUiSettings()
{
    SharedUiSettingsSnapshot snapshot;
    std::ifstream input(sharedUiSettingsPath());
    if (!input.is_open())
        return snapshot;

    bool inGeneral = false;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
            continue;

        if (trimmed.front() == '[' && trimmed.back() == ']') {
            inGeneral = trimAscii(trimmed.substr(1, trimmed.size() - 2)) == "General";
            continue;
        }

        if (!inGeneral)
            continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;

        const std::string key = trimAscii(line.substr(0, eq));
        const std::string value = trimAscii(line.substr(eq + 1));
        if (key == "focusPeakingEnabled")
            snapshot.focusPeakingEnabled = parseUiSettingsBool(value, snapshot.focusPeakingEnabled);
        else if (key == "focusPeakingThreshold") {
            if (const auto parsed = parseDoubleValue(value))
                snapshot.focusPeakingThreshold = std::clamp(*parsed, 0.0, 1.0);
        } else if (key == "focusPeakingColor")
            snapshot.focusPeakingColor = normalizeFocusPeakingColorValue(value);
        else if (key == "zebraEnabled")
            snapshot.zebraEnabled = parseUiSettingsBool(value, snapshot.zebraEnabled);
        else if (key == "zebraThreshold") {
            if (const auto parsed = parseDoubleValue(value))
                snapshot.zebraThreshold = std::clamp(*parsed, 0.0, 1.0);
        } else if (key == "anamorphicDesqueezeEnabled")
            snapshot.anamorphicDesqueezeEnabled = parseUiSettingsBool(value, snapshot.anamorphicDesqueezeEnabled);
        else if (key == "anamorphicRatio")
            snapshot.anamorphicRatio = normalizeAnamorphicRatioValue(value);
        else if (key == "falseColorEnabled")
            snapshot.falseColorEnabled = parseUiSettingsBool(value, snapshot.falseColorEnabled);
        else if (key == "falseColorMode") {
            if (const auto parsed = parseIntegerValue(value))
                snapshot.falseColorMode = static_cast<int>(std::clamp<long long>(*parsed, 0, 3));
        }
        else if (key == "lutPreviewEnabled")
            snapshot.lutPreviewEnabled = parseUiSettingsBool(value, snapshot.lutPreviewEnabled);
        else if (key == "lutPreviewFile")
            snapshot.lutPreviewFile = value;
        else if (key == "guidesEnabled")
            snapshot.guidesEnabled = parseUiSettingsBool(value, snapshot.guidesEnabled);
        else if (key == "guidesType")
            snapshot.guidesType = normalizeGuidesTypeValue(value);
        else if (key == "guidesThickness") {
            if (const auto parsed = parseIntegerValue(value))
                snapshot.guidesThickness = static_cast<int>(std::clamp<long long>(*parsed, 1, 4));
        }
        else if (key == "centerMarkerEnabled")
            snapshot.centerMarkerEnabled = parseUiSettingsBool(value, snapshot.centerMarkerEnabled);
        else if (key == "centerMarkerType")
            snapshot.centerMarkerType = normalizeCenterMarkerTypeValue(value);
        else if (key == "grayscaleEnabled")
            snapshot.grayscaleEnabled = parseUiSettingsBool(value, snapshot.grayscaleEnabled);
        else if (key == "smpteEnabled")
            snapshot.smpteEnabled = parseUiSettingsBool(value, snapshot.smpteEnabled);
        else if (key == "externalMonitorEnabled")
            snapshot.externalMonitorEnabled = parseUiSettingsBool(value, snapshot.externalMonitorEnabled);
        else if (key == "externalMonitorMode")
            snapshot.externalMonitorMode = normalizeExternalMonitorModeValue(value);
        else if (key == "dualSensorEnabled")
            snapshot.dualSensorEnabled = parseUiSettingsBool(value, snapshot.dualSensorEnabled);
        else if (key == "previewSource")
            snapshot.previewSource = apertar::dualsettings::normalizePreviewSource(value);
        else if (key == "hdmi1Source")
            snapshot.hdmi1Source = apertar::dualsettings::normalizeHdmi1Source(value);
        else if (key == "previewWipe")
            snapshot.previewWipe = apertar::dualsettings::normalizePercent(value, apertar::dualsettings::kPreviewWipeDefault);
        else if (key == "previewStack")
            snapshot.previewStack = parseUiSettingsBool(value, snapshot.previewStack);
        else if (key == "previewOpacity")
            snapshot.previewOpacity = apertar::dualsettings::normalizePercent(value, apertar::dualsettings::kPreviewOpacityDefault);
        else if (key == "previewWipeDirection")
            snapshot.previewWipeDirection = apertar::dualsettings::normalizeWipeDirection(value);
        else if (key == "recordCameras")
            snapshot.recordCameras = apertar::dualsettings::normalizeRecordCameras(value);
        else if (key == "cam1Settings")
            snapshot.cam1Settings = apertar::dualsettings::normalizeCam1Settings(value);
        else if (key == "cam1Mode")
            snapshot.cam1Mode = apertar::dualsettings::normalizeCam1Mode(value);
        else if (key == "externalMonitorInfoOverlay")
            snapshot.externalMonitorInfoOverlay = normalizeExternalMonitorInfoOverlayValue(value);
        else if (key == "externalMonitorOrientation")
            snapshot.externalMonitorOrientation = normalizeExternalMonitorOrientationValue(value);
        else if (key == "timecodeMode")
            snapshot.timecodeMode = value == "Rec Run" ? "Rec Run" : "Free Run";
        else if (key == "fileTimecodeSeparate")
            snapshot.fileTimecodeSeparate = parseUiSettingsBool(value, false);
        else if (key == "photoModeEnabled")
            snapshot.photoModeEnabled = parseUiSettingsBool(value, snapshot.photoModeEnabled);
        else if (key == "photoLongExposureEnabled")
            snapshot.photoLongExposureEnabled = parseUiSettingsBool(value, false);
        else if (key == "photoBracketingEnabled")
            snapshot.photoBracketingEnabled = parseUiSettingsBool(value, false);
        else if (key == "photoBracketingEv") {
            if (const auto parsed = parseDoubleValue(value); parsed && std::isfinite(*parsed))
                snapshot.photoBracketingEv = std::round(std::clamp(*parsed, 1.0 / 3.0, 3.0) * 3.0) / 3.0;
        }
        else if (key == "photoTimer")
            snapshot.photoTimer = normalizePhotoTimerValue(value);
        else if (key == "photoBurst")
            snapshot.photoBurst = normalizePhotoBurstValue(value);
        else if (key == "photoFormat")
            snapshot.photoFormat = normalizePhotoFormatValue(value);
        else if (key == "photoTimelapse")
            snapshot.photoTimelapse = normalizePhotoTimelapseValue(value);
        else if (key == "uiOrientation")
            snapshot.uiOrientation = normalizeUiOrientationValue(value);
        else if (key == "cameraControlsOpacity") {
            if (const auto parsed = parseDoubleValue(value))
                snapshot.cameraControlsOpacity = std::clamp(*parsed, 0.15, 1.0);
        }
        else if (key == "cameraControlsMode")
            snapshot.cameraControlsMode = normalizeCameraControlsModeValue(value);
        else if (key == "dateTimeOverlayEnabled")
            snapshot.dateTimeOverlayEnabled = parseUiSettingsBool(value, snapshot.dateTimeOverlayEnabled);
        else if (key == "recordingFrameEnabled")
            snapshot.recordingFrameEnabled = parseUiSettingsBool(value, snapshot.recordingFrameEnabled);
        else if (key == "frameBufferBarEnabled")
            snapshot.frameBufferBarEnabled = parseUiSettingsBool(value, snapshot.frameBufferBarEnabled);
        else if (key == "recordingRedTimecodeEnabled")
            snapshot.recordingRedTimecodeEnabled = parseUiSettingsBool(value, snapshot.recordingRedTimecodeEnabled);
        else if (key == "audioRecordedOutlineEnabled")
            snapshot.audioRecordedOutlineEnabled = parseUiSettingsBool(value, snapshot.audioRecordedOutlineEnabled);
        else if (key == "cameraViewTapRecordEnabled")
            snapshot.cameraViewTapRecordEnabled = parseUiSettingsBool(value, snapshot.cameraViewTapRecordEnabled);
        else if (key == "recordAudioEnabled")
            snapshot.recordAudioEnabled = parseUiSettingsBool(value, snapshot.recordAudioEnabled);
        else if (key == "soundRecorderEnabled")
            snapshot.soundRecorderEnabled = parseUiSettingsBool(value, snapshot.soundRecorderEnabled);
        else if (key == "recordGyroEnabled")
            snapshot.recordGyroEnabled = parseUiSettingsBool(value, snapshot.recordGyroEnabled);
        else if (key == "liveAudioMonitoringEnabled")
            snapshot.liveAudioMonitoringEnabled = parseUiSettingsBool(value, snapshot.liveAudioMonitoringEnabled);
        else if (key == "audioMeterEnabled")
            snapshot.audioMeterEnabled = parseUiSettingsBool(value, snapshot.audioMeterEnabled);
        else if (key == "audioInputDevice")
            snapshot.audioInputDevice = value;
        else if (key == "audioOutputDevice")
            snapshot.audioOutputDevice = value;
        else if (key == "audioSampleFormat")
            snapshot.audioSampleFormat = validAudioFormat(value) ? value : "auto";
        else if (key == "audioChannels")
            snapshot.audioChannels = value;
        else if (key == "audioSampleRate") {
            if (const auto parsed = parseIntegerValue(value))
                snapshot.audioSampleRate = int(std::clamp<long long>(*parsed, 0, 192000));
        }
        else if (key == "inputVolume") {
            if (const auto parsed = parseIntegerValue(value))
                snapshot.inputVolume = static_cast<int>(std::clamp<long long>(*parsed, 0, 100));
        } else if (key == "headphoneVolume") {
            if (const auto parsed = parseIntegerValue(value))
                snapshot.headphoneVolume = static_cast<int>(std::clamp<long long>(*parsed, 0, 100));
        } else if (key == "batteryType") {
            snapshot.batteryType = normalizeBatteryTypeValue(value);
        } else if (key == "batteryCapacity") {
            snapshot.batteryCapacity = normalizedBatteryCapacityForType(snapshot.batteryType, value);
        } else if (key == "customBatteryWh") {
            if (const auto parsed = parseIntegerValue(value))
                snapshot.customBatteryWh = static_cast<int>(std::clamp<long long>(*parsed, 10, 500));
        } else if (key == "customBatteryFullVoltage") {
            if (const auto parsed = parseDoubleValue(value)) {
                snapshot.customBatteryFullVoltage =
                    clampBatteryVoltageValue(*parsed, batteryDefaultFullVoltage(snapshot.batteryType));
                if (snapshot.customBatteryFullVoltage <= snapshot.customBatteryEmptyVoltage)
                    snapshot.customBatteryEmptyVoltage = std::max(0.5, snapshot.customBatteryFullVoltage - 0.1);
            }
        } else if (key == "customBatteryEmptyVoltage") {
            if (const auto parsed = parseDoubleValue(value)) {
                snapshot.customBatteryEmptyVoltage =
                    std::min(clampBatteryVoltageValue(*parsed, batteryDefaultEmptyVoltage(snapshot.batteryType)),
                             snapshot.customBatteryFullVoltage - 0.1);
            }
        } else if (key == "sleepMode") {
            snapshot.sleepMode = normalizeSleepModeValue(value);
        } else if (key == "standbyTimeoutSeconds") {
            if (const auto parsed = parseDoubleValue(value))
                snapshot.standbyTimeoutSeconds = static_cast<int>(std::clamp(*parsed, 0.0, 86400.0));
        } else if (key == "standbyUsbPowerOff") {
            snapshot.standbyUsbPowerOff = parseUiSettingsBool(value, false);
        } else if (key == "hotspotSsid") {
            if (!trimAscii(value).empty())
                snapshot.hotspotSsid = trimAscii(value);
        } else if (key == "hotspotPassword") {
            if (value.size() >= 8)
                snapshot.hotspotPassword = value;
        } else if (key == "favoritesOrder") {
            snapshot.favoritesOrder = parseFavoritesOrderValue(value);
        } else if (key == "isoSteps") {
            snapshot.isoSteps = parseValueStepsList(value, 50.0, 51200.0);
        } else if (key == "shutterAngleSteps") {
            snapshot.shutterAngleSteps = parseValueStepsList(value, 1.0, 360.0);
        } else if (key == "fpsSteps") {
            snapshot.fpsSteps = parseValueStepsList(value, 1.0, 280.0);
        } else if (key == "wbSteps") {
            snapshot.wbSteps = parseValueStepsList(value, 1500.0, 12000.0);
        } else if (key == "isoFree") {
            snapshot.isoFree = parseUiSettingsBool(value, false);
        } else if (key == "shutterAngleFree") {
            snapshot.shutterAngleFree = parseUiSettingsBool(value, false);
        } else if (key == "fpsFree") {
            snapshot.fpsFree = parseUiSettingsBool(value, false);
        } else if (key == "wbFree") {
            snapshot.wbFree = parseUiSettingsBool(value, false);
        } else if (key == "isoFreeIncrement" || key == "shutterAngleFreeIncrement" ||
                   key == "fpsFreeIncrement" || key == "wbFreeIncrement") {
            if (const auto parsed = parseDoubleValue(value); parsed && std::isfinite(*parsed) && *parsed > 0.0) {
                if (key == "isoFreeIncrement")
                    snapshot.isoFreeIncrement = std::clamp(*parsed, 1.0, 10000.0);
                else if (key == "shutterAngleFreeIncrement")
                    snapshot.shutterAngleFreeIncrement = std::clamp(*parsed, 0.1, 180.0);
                else if (key == "fpsFreeIncrement")
                    snapshot.fpsFreeIncrement = std::clamp(*parsed, 0.001, 100.0);
                else
                    snapshot.wbFreeIncrement = std::clamp(*parsed, 10.0, 5000.0);
            }
        } else if (key == "flickerFreeShutterAngles") {
            snapshot.flickerFreeShutterAngles = parseUiSettingsBool(value, false);
        } else if (key == "mainsHz") {
            if (const auto parsed = parseDoubleValue(value))
                snapshot.mainsHz = std::llround(*parsed) == 60 ? 60 : 50;
        }
    }

    return snapshot;
}

// The dual-sensor settings as the `ui` object of /api/state carries them (no braces).
std::string dualSensorUiStateJson(const SharedUiSettingsSnapshot &ui)
{
    return std::string("\"dual_sensor_enabled\":") + (ui.dualSensorEnabled ? "true" : "false")
           + ",\"preview_source\":\"" + escapeJson(ui.previewSource) + "\""
           + ",\"hdmi1_source\":\"" + escapeJson(ui.hdmi1Source) + "\""
           + ",\"preview_wipe\":" + std::to_string(ui.previewWipe)
           + ",\"preview_stack\":" + (ui.previewStack ? "true" : "false")
           + ",\"preview_opacity\":" + std::to_string(ui.previewOpacity)
           + ",\"preview_wipe_direction\":\"" + (ui.previewWipeDirection == "Vertical" ? "vertical" : "horizontal") + "\""
           + ",\"record_cameras\":\"" + escapeJson(ui.recordCameras) + "\""
           + ",\"cam1_settings\":\"" + escapeJson(ui.cam1Settings) + "\""
           + ",\"cam1_mode\":\"" + escapeJson(ui.cam1Mode) + "\"";
}

// The `cam1` object and `record_cameras` for both state bodies (design 4.5), with a leading comma; "" when cam1 is not
// configured, so a one-sensor rig, or the switch off, keeps today's state byte for byte. Reads the relay's snapshot
// only: no commandMutex_, no controller accessor.
std::string cam1WordOf(const ControlClient::Snapshot &cam1)
{
    cam1state::RankInputs rank;
    rank.linked = cam1.linked;
    rank.lost = cam1.lost;
    rank.sensorMissing = cam1.sensorMissing;
    rank.recording = cam1.recording;
    rank.writing = cam1.writing;
    rank.refused = cam1.refused;
    rank.standby = cam1.standby;
    rank.pending = cam1.pending;
    return cam1state::word(rank);
}

// The record_cameras word (design 6.1): a running take with cam1 in it names its own cameras, otherwise the policy's
// answer for the next press. "" when cam1 is not configured.
std::string recordCamerasNow(const ControlClient &client, const SharedUiSettingsSnapshot &ui, bool cam0Recording)
{
    if (!client.configured())
        return {};
    const ControlClient::Snapshot cam1 = client.snapshot();
    if (cam1.inTake)
        return cam1.takeCam1Only ? "cam1" : "both";
    cam1state::RecordCamerasInputs cameras;
    cameras.recordCameras = ui.recordCameras;
    cameras.previewSource = ui.previewSource;
    cameras.hdmi1Source = ui.hdmi1Source;
    cameras.soundRecorder = ui.soundRecorderEnabled;
    cameras.cam0Recording = cam0Recording;
    cameras.cam1State = cam1WordOf(cam1);
    cameras.busyDropped = cam1.pending > 0 && cam1.busyForMs >= cam1state::kBusyDropMs;
    return cam1state::recordCamerasWord(cameras);
}

std::string cam1StateMembers(const ControlClient &client, const SharedUiSettingsSnapshot &ui, bool cam0Recording)
{
    if (!client.configured())
        return {};
    const ControlClient::Snapshot cam1 = client.snapshot();
    const std::string word = cam1WordOf(cam1);

    cam1state::Cam1View view;
    view.state = word;
    view.message = cam1.message;
    view.droppedFrames = cam1.droppedFrames;
    view.settings = cam1.settings;
    view.sensor = cam1.sensor;
    view.sensorMono = cam1.sensorMono;
    view.locked = cam1.locked;           // the live sync check (design 7.6): both Cores locked, equal fps, skew in the bound
    view.skewKnown = cam1.skewKnown;
    view.skewUs = cam1.skewUs;

    return "," + cam1state::objectJson(view) + ",\"record_cameras\":\"" + recordCamerasNow(client, ui, cam0Recording) + "\"";
}

// The running (or last) take's folder name and, for a take with start_us, the slots of its first and last frame
// (design 6.2, 8.1), with a leading comma, for both state bodies. Lock-free: the controller's TakeInfo.
std::string takeSlotMembers(const CameraController::TakeSnapshot &take)
{
    return std::string(",\"recording_first_slot\":") + (take.firstSlot ? std::to_string(*take.firstSlot) : std::string("null"))
           + ",\"recording_last_slot\":" + (take.lastSlot ? std::to_string(*take.lastSlot) : std::string("null"))
           + ",\"recording_clip_name\":\"" + escapeJson(take.clipName) + "\"";
}

// A whole-number record_start / record_stop field (start_us, stop_us, tc_offset_us): absent is fine (*present false),
// present and not a whole number within 2^53 is false.
bool wholeNumberField(const ControlCommand &command, const char *key, int64_t *value, bool *present)
{
    *present = command.fields.count(key) != 0;
    if (!*present)
        return true;
    const auto number = command.number(key);
    if (!number || !std::isfinite(*number) || *number != std::floor(*number) || std::fabs(*number) > 9.0e15)
        return false;
    *value = static_cast<int64_t>(*number);
    return true;
}

std::map<std::string, std::string> readSharedUiGeneralSettingsMap()
{
    std::map<std::string, std::string> values;
    std::ifstream input(sharedUiSettingsPath());
    if (!input.is_open())
        return values;

    bool inGeneral = false;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        const std::string trimmed = trimAscii(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
            continue;

        if (trimmed.front() == '[' && trimmed.back() == ']') {
            inGeneral = trimAscii(trimmed.substr(1, trimmed.size() - 2)) == "General";
            continue;
        }

        if (!inGeneral)
            continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;

        values[trimAscii(line.substr(0, eq))] = trimAscii(line.substr(eq + 1));
    }

    return values;
}

// The secondary writes no UI.conf of any kind (design 3.3): set once in start(), before any command can run. A blocked
// write reports success, as a write that changed nothing does.
std::atomic<bool> &uiConfWritesBlocked()
{
    static std::atomic<bool> blocked{false};
    return blocked;
}

bool updateSharedUiGeneralSettings(const std::vector<std::pair<std::string, std::string>> &updates)
{
    if (updates.empty() || uiConfWritesBlocked().load(std::memory_order_relaxed))
        return true;

    const std::filesystem::path path = sharedUiSettingsPath();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec)
        return false;

    settingsFile::QtIniLock settingsLock(path);
    if (!settingsLock) {
        std::cerr << "ApertarCore could not lock shared settings: " << path << '\n';
        return false;
    }
    std::vector<std::string> lines;
    {
        std::ifstream input(path);
        std::string line;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            lines.push_back(line);
        }
    }

    size_t generalHeader = lines.size();
    size_t generalBegin = lines.size();
    size_t generalEnd = lines.size();
    bool inGeneral = false;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string trimmed = trimAscii(lines[i]);
        if (trimmed.size() >= 2 && trimmed.front() == '[' && trimmed.back() == ']') {
            const bool isGeneral = trimAscii(trimmed.substr(1, trimmed.size() - 2)) == "General";
            if (inGeneral && generalEnd == lines.size())
                generalEnd = i;
            inGeneral = isGeneral;
            if (isGeneral) {
                generalHeader = i;
                generalBegin = i + 1;
            }
        }
    }
    if (inGeneral && generalEnd == lines.size())
        generalEnd = lines.size();

    if (generalHeader == lines.size()) {
        if (!lines.empty() && !lines.back().empty())
            lines.push_back(std::string());
        generalHeader = lines.size();
        lines.push_back("[General]");
        generalBegin = generalHeader + 1;
        generalEnd = generalBegin;
    }

    for (const auto &[key, value] : updates) {
        bool replaced = false;
        for (size_t i = generalBegin; i < generalEnd; ++i) {
            const std::string trimmed = trimAscii(lines[i]);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
                continue;
            if (trimmed.front() == '[' && trimmed.back() == ']')
                break;

            const size_t eq = lines[i].find('=');
            if (eq == std::string::npos)
                continue;

            if (trimAscii(lines[i].substr(0, eq)) == key) {
                lines[i] = key + "=" + value;
                replaced = true;
                break;
            }
        }

        if (!replaced) {
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(generalEnd), key + "=" + value);
            ++generalEnd;
        }
    }

    std::ostringstream output;
    for (const auto &line : lines) output << line << '\n';
    return settingsFile::atomicWrite(path, output.str());
}

std::string normalizeMountPath(std::string path)
{
    while (path.size() > 1 && path.back() == '/')
        path.pop_back();
    return path;
}

std::string decodeProcMountField(const std::string &value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 3 < value.size() &&
            std::isdigit(static_cast<unsigned char>(value[i + 1])) &&
            std::isdigit(static_cast<unsigned char>(value[i + 2])) &&
            std::isdigit(static_cast<unsigned char>(value[i + 3]))) {
            const int code =
                ((value[i + 1] - '0') * 64) +
                ((value[i + 2] - '0') * 8) +
                (value[i + 3] - '0');
            decoded.push_back(static_cast<char>(code));
            i += 3;
            continue;
        }
        decoded.push_back(value[i]);
    }
    return decoded;
}

std::string normalizedVolumeLabel(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::toupper(ch));
    });

    size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start])))
        ++start;

    size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])))
        --end;

    return value.substr(start, end - start);
}

std::string mediaTypeLabelForVolumeLabel(const std::string &volumeLabel)
{
    const std::string normalized = normalizedVolumeLabel(volumeLabel);
    if (normalized == "CFE-RAW")
        return "CFExpress Type B";
    if (normalized == "SSD-RAW" || normalized == "NVME-RAW")
        return "NVMe M.2 SSD";
    if (normalized == "USB-RAW")
        return "External USB";
    if (normalized == "RAW")
        return "CFExpress Type B";
    return "CFExpress Type B";
}

std::string mediaTypeLabelForDeviceAndVolumeLabel(const std::string &devicePath,
                                                  const std::string &volumeLabel)
{
    const std::string normalized = normalizedVolumeLabel(volumeLabel);
    if (normalized == "CFE-RAW" || normalized == "RAW")
        return "CFExpress Type B";
    if (normalized == "SSD-RAW" || normalized == "NVME-RAW")
        return "NVMe M.2 SSD";
    if (normalized == "USB-RAW")
        return "External USB";
    if (devicePath.rfind("/dev/sd", 0) == 0)
        return "External USB";
    if (devicePath.rfind("/dev/nvme", 0) == 0)
        return "NVMe M.2 SSD";
    return mediaTypeLabelForVolumeLabel(volumeLabel);
}

bool isMountedPath(const std::string &mountPath)
{
    const std::string wanted = normalizeMountPath(mountPath);
    std::ifstream input("/proc/mounts");
    std::string device;
    std::string mountedAt;
    std::string type;
    std::string options;
    while (input >> device >> mountedAt >> type >> options) {
        std::string ignored;
        std::getline(input, ignored);
        if (normalizeMountPath(decodeProcMountField(mountedAt)) == wanted)
            return true;
    }
    return false;
}

std::string mountedDeviceForPath(const std::string &mountPath)
{
    const std::string wanted = normalizeMountPath(mountPath);
    std::ifstream input("/proc/mounts");
    std::string device;
    std::string mountedAt;
    std::string type;
    std::string options;
    while (input >> device >> mountedAt >> type >> options) {
        std::string ignored;
        std::getline(input, ignored);
        if (normalizeMountPath(decodeProcMountField(mountedAt)) == wanted)
            return decodeProcMountField(device);
    }
    return {};
}

std::string volumeLabelForDevicePath(const std::string &devicePath)
{
    if (devicePath.empty() || devicePath.rfind("/dev/", 0) != 0)
        return {};

    const ShellCommandResult lsblkLabel =
        runShellCommandCapture("lsblk -no LABEL " + shellQuote(devicePath));
    if (lsblkLabel.exitCode == 0) {
        const std::string label = trimAscii(lsblkLabel.output);
        if (!label.empty())
            return label;
    }

    std::error_code ec;
    const std::filesystem::path canonicalDevice = std::filesystem::weakly_canonical(devicePath, ec);
    if (ec)
        return {};

    const std::filesystem::path labelsDir("/dev/disk/by-label");
    if (!std::filesystem::exists(labelsDir, ec) || !std::filesystem::is_directory(labelsDir, ec))
        return {};

    for (const auto &entry : std::filesystem::directory_iterator(labelsDir, ec)) {
        if (ec)
            break;
        const std::filesystem::path resolved = std::filesystem::weakly_canonical(entry.path(), ec);
        if (ec) {
            ec.clear();
            continue;
        }
        if (resolved == canonicalDevice)
            return entry.path().filename().string();
    }

    return {};
}

std::string normalizedFormatFilesystemType(const std::string &value)
{
    std::string normalized = lowerAscii(trimAscii(value));
    normalized.erase(std::remove_if(normalized.begin(), normalized.end(), [](unsigned char ch) {
        return std::isspace(ch) || ch == '-';
    }), normalized.end());

    if (normalized == "exfat")
        return "exfat";
    if (normalized == "fat32" || normalized == "vfat")
        return "vfat";
    if (normalized == "ntfs")
        return "ntfs";
    if (normalized == "ext4")
        return "ext4";

    return {};
}

std::string formatFilesystemDisplayName(const std::string &filesystemType)
{
    const std::string normalized = normalizedFormatFilesystemType(filesystemType);
    if (normalized == "exfat")
        return "exFAT";
    if (normalized == "vfat")
        return "FAT32";
    if (normalized == "ntfs")
        return "NTFS";
    if (normalized == "ext4")
        return "ext4";
    return "selected filesystem";
}

std::string formatFilesystemToolName(const std::string &filesystemType)
{
    const std::string normalized = normalizedFormatFilesystemType(filesystemType);
    if (normalized == "exfat")
        return "mkfs.exfat";
    if (normalized == "vfat")
        return "mkfs.vfat";
    if (normalized == "ntfs")
        return "mkfs.ntfs";
    if (normalized == "ext4")
        return "mkfs.ext4";
    return "mkfs";
}

std::string formatFilesystemToolPath(const std::string &filesystemType)
{
    const std::string normalized = normalizedFormatFilesystemType(filesystemType);
    if (normalized == "exfat") {
        return existingExecutablePath({
            "/usr/sbin/mkfs.exfat",
            "/sbin/mkfs.exfat",
            "/usr/bin/mkfs.exfat",
            "/bin/mkfs.exfat",
        });
    }
    if (normalized == "vfat") {
        return existingExecutablePath({
            "/usr/sbin/mkfs.vfat",
            "/sbin/mkfs.vfat",
            "/usr/sbin/mkdosfs",
            "/sbin/mkdosfs",
        });
    }
    if (normalized == "ntfs") {
        return existingExecutablePath({
            "/usr/sbin/mkfs.ntfs",
            "/sbin/mkfs.ntfs",
            "/usr/sbin/mkntfs",
            "/sbin/mkntfs",
        });
    }
    return {};
}

std::string volumeLabelForFormat(std::string label, const std::string &filesystemType)
{
    label = trimAscii(label);
    if (label.empty())
        label = "RAW";

    const std::string normalized = normalizedFormatFilesystemType(filesystemType);
    if (normalized == "vfat") {
        std::string sanitized;
        for (unsigned char ch : label) {
            if (std::isalnum(ch) || ch == ' ' || ch == '-' || ch == '_')
                sanitized.push_back(static_cast<char>(std::toupper(ch)));
        }
        sanitized = trimAscii(sanitized);
        if (sanitized.size() > 11)
            sanitized.resize(11);
        return sanitized.empty() ? "RAW" : sanitized;
    }

    const size_t maxLength = normalized == "exfat" ? 15
        : (normalized == "ext4" ? 16
           : (normalized == "ntfs" ? 128 : label.size()));
    if (label.size() > maxLength)
        label.resize(maxLength);
    return label.empty() ? "RAW" : label;
}

std::string decodeLsblkValue(const std::string &value)
{
    std::string out;
    out.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 3 < value.size() && value[i + 1] == 'x') {
            const std::string hex = value.substr(i + 2, 2);
            char *end = nullptr;
            const long parsed = std::strtol(hex.c_str(), &end, 16);
            if (end && *end == '\0') {
                out.push_back(static_cast<char>(parsed));
                i += 3;
                continue;
            }
        }
        if (value[i] == '\\' && i + 1 < value.size()) {
            out.push_back(value[i + 1]);
            ++i;
            continue;
        }
        out.push_back(value[i]);
    }
    return out;
}

std::map<std::string, std::string> parseLsblkPairs(const std::string &line)
{
    std::map<std::string, std::string> fields;
    static const std::regex pairPattern(R"LSBLK(([A-Z0-9_]+)="((?:\\.|[^"])*)")LSBLK");
    std::sregex_iterator it(line.begin(), line.end(), pairPattern);
    std::sregex_iterator end;
    while (it != end) {
        fields[(*it)[1].str()] = decodeLsblkValue((*it)[2].str());
        ++it;
    }
    return fields;
}

struct MediaDriveCandidate
{
    std::string devicePath;
    std::string displayName;
    std::string label;
    std::string model;
    std::string filesystemType;
    std::string sizeText;
    std::string mountPoint;
};

std::string formatDriveBytesHuman(uint64_t bytes)
{
    static constexpr const char *kUnits[] = { "B", "KB", "MB", "GB", "TB" };
    double value = static_cast<double>(bytes);
    size_t unitIndex = 0;
    while (value >= 1024.0 && unitIndex < (sizeof(kUnits) / sizeof(kUnits[0])) - 1) {
        value /= 1024.0;
        ++unitIndex;
    }

    std::ostringstream out;
    const int precision = (value >= 100.0 || unitIndex == 0) ? 0 : 1;
    out << std::fixed << std::setprecision(precision) << value << ' ' << kUnits[unitIndex];
    return out.str();
}

bool isSystemMountPoint(const std::string &mountPoint)
{
    const std::string normalized = normalizeMountPath(mountPoint);
    return normalized == "/" || normalized.rfind("/boot", 0) == 0;
}

std::string mapValue(const std::map<std::string, std::string> &fields, const std::string &key)
{
    const auto it = fields.find(key);
    return it == fields.end() ? std::string() : it->second;
}

std::vector<MediaDriveCandidate> scanMountableMediaDrives(const std::string &mountPath,
                                                          bool forceRefresh = false)
{
    static std::mutex cacheMutex;
    static std::chrono::steady_clock::time_point lastScanTime{};
    static std::string lastScanMountPath;
    static std::vector<MediaDriveCandidate> lastScanResult;

    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (!forceRefresh &&
            lastScanMountPath == mountPath &&
            now - lastScanTime < std::chrono::seconds(3)) {
            return lastScanResult;
        }
    }

    const ShellCommandResult result = runShellCommandCapture(
        "lsblk -P -b -o NAME,PATH,TYPE,SIZE,FSTYPE,LABEL,MODEL,TRAN,RM,RO,MOUNTPOINT,PKNAME");
    if (result.exitCode != 0) {
        std::lock_guard<std::mutex> lock(cacheMutex);
        lastScanTime = now;
        lastScanMountPath = mountPath;
        lastScanResult.clear();
        return {};
    }

    std::vector<std::map<std::string, std::string>> rows;
    std::istringstream input(result.output);
    std::string line;
    while (std::getline(input, line)) {
        line = trimAscii(line);
        if (line.empty())
            continue;
        auto fields = parseLsblkPairs(line);
        if (!fields.empty())
            rows.push_back(std::move(fields));
    }

    std::set<std::string> systemDevices;
    for (const auto &fields : rows) {
        if (!isSystemMountPoint(mapValue(fields, "MOUNTPOINT")))
            continue;

        const std::string path = mapValue(fields, "PATH");
        if (path.empty())
            continue;
        systemDevices.insert(path);

        const std::string parentName = mapValue(fields, "PKNAME");
        if (!parentName.empty())
            systemDevices.insert("/dev/" + parentName);
    }

    const std::string wantedMountPath = normalizeMountPath(mountPath);
    std::set<std::string> seenDevices;
    std::set<std::string> seenDisplayNames;
    std::vector<MediaDriveCandidate> candidates;

    for (const auto &fields : rows) {
        const std::string path = mapValue(fields, "PATH");
        const std::string type = mapValue(fields, "TYPE");
        const std::string fsType = lowerAscii(mapValue(fields, "FSTYPE"));
        const std::string mountPoint = normalizeMountPath(mapValue(fields, "MOUNTPOINT"));
        const std::string parentName = mapValue(fields, "PKNAME");
        const std::string parentPath = parentName.empty() ? path : "/dev/" + parentName;

        if (path.empty() || seenDevices.count(path) > 0)
            continue;
        if (mapValue(fields, "RO") == "1")
            continue;
        if (type != "part" && !(type == "disk" && !fsType.empty()))
            continue;
        if (fsType.empty())
            continue;
        if (systemDevices.count(path) > 0 || systemDevices.count(parentPath) > 0)
            continue;
        if (!mountPoint.empty() && mountPoint != wantedMountPath)
            continue;

        std::string baseName = trimAscii(mapValue(fields, "LABEL"));
        if (baseName.empty())
            baseName = trimAscii(mapValue(fields, "MODEL"));
        if (baseName.empty())
            baseName = path;

        uint64_t sizeBytes = 0;
        try {
            sizeBytes = static_cast<uint64_t>(std::stoull(mapValue(fields, "SIZE")));
        } catch (...) {
            sizeBytes = 0;
        }

        const std::string sizeText = formatDriveBytesHuman(sizeBytes);
        std::string fsUpper = fsType;
        std::transform(fsUpper.begin(), fsUpper.end(), fsUpper.begin(), [](unsigned char ch) {
            return static_cast<char>(std::toupper(ch));
        });

        std::string displayName = baseName + " • " + path + " • " + fsUpper + " • " + sizeText;
        if (seenDisplayNames.count(displayName) > 0)
            displayName += " • " + path;

        candidates.push_back(MediaDriveCandidate{
            path,
            displayName,
            trimAscii(mapValue(fields, "LABEL")),
            trimAscii(mapValue(fields, "MODEL")),
            fsType,
            sizeText,
            mountPoint,
        });
        seenDevices.insert(path);
        seenDisplayNames.insert(displayName);
    }

    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        lastScanTime = now;
        lastScanMountPath = mountPath;
        lastScanResult = candidates;
    }
    return candidates;
}

std::string jsonMediaDriveArray(const std::vector<MediaDriveCandidate> &drives)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < drives.size(); ++i) {
        if (i > 0)
            out << ',';
        out << "{"
            << "\"device_path\":\"" << escapeJson(drives[i].devicePath) << "\""
            << ",\"display_name\":\"" << escapeJson(drives[i].displayName) << "\""
            << ",\"label\":\"" << escapeJson(drives[i].label) << "\""
            << ",\"model\":\"" << escapeJson(drives[i].model) << "\""
            << ",\"filesystem_type\":\"" << escapeJson(drives[i].filesystemType) << "\""
            << ",\"size_text\":\"" << escapeJson(drives[i].sizeText) << "\""
            << ",\"mount_point\":\"" << escapeJson(drives[i].mountPoint) << "\""
            << "}";
    }
    out << ']';
    return out.str();
}

std::filesystem::path executableDirectory()
{
    std::error_code ec;
    const std::filesystem::path exePath = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path() : exePath.parent_path();
}

std::optional<std::filesystem::path> webIconsDirectory()
{
    const std::filesystem::path exeDir = executableDirectory();
    const std::array<std::filesystem::path, 5> candidates{{
        std::filesystem::current_path() / "src" / "web" / "icons",
        exeDir / ".." / "src" / "web" / "icons",
        exeDir / ".." / "ApertarCore" / "src" / "web" / "icons",
        exeDir / ".." / ".." / "src" / "web" / "icons",
        exeDir / ".." / ".." / "ApertarCore" / "src" / "web" / "icons",
    }};

    std::error_code ec;
    for (const auto &candidate : candidates) {
        if (candidate.empty())
            continue;
        if (std::filesystem::exists(candidate, ec) && std::filesystem::is_directory(candidate, ec))
            return std::filesystem::weakly_canonical(candidate, ec);
        ec.clear();
    }

    return std::nullopt;
}

std::optional<std::string> readBinaryFileString(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open())
        return std::nullopt;

    return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

std::string readTextFileTrimmed(const std::filesystem::path &path)
{
    if (const auto bytes = readBinaryFileString(path)) {
        std::string text = *bytes;
        std::replace(text.begin(), text.end(), '\0', ' ');
        return trimAscii(text);
    }
    return {};
}

struct AudioDeviceOption
{
    std::string id;
    std::string label;
    std::string displayLabel;
    bool usb = false;
    bool hdmi = false;
};

struct AudioDeviceSnapshot
{
    std::vector<AudioDeviceOption> inputOptions;
    std::vector<AudioDeviceOption> outputOptions;
};

std::string preferredHardwareAudioLabel(const std::string &cardLabel,
                                        const std::string &deviceLabel,
                                        const std::string &cardId)
{
    const std::string trimmedCardLabel = trimAscii(cardLabel);
    const std::string trimmedDeviceLabel = trimAscii(deviceLabel);
    const std::string trimmedCardId = trimAscii(cardId);

    const auto isGeneric = [](const std::string &value) {
        const std::string lower = toLowerAsciiCopy(trimAscii(value));
        return lower.empty()
            || lower == "usb audio"
            || lower == "audio"
            || lower.find("playback") != std::string::npos
            || lower.find("capture") != std::string::npos;
    };

    if (!trimmedCardLabel.empty() && !isGeneric(trimmedCardLabel))
        return trimmedCardLabel;
    if (!trimmedDeviceLabel.empty())
        return trimmedDeviceLabel;
    if (!trimmedCardLabel.empty())
        return trimmedCardLabel;
    return trimmedCardId;
}

std::vector<AudioDeviceOption> parseAlsaHardwareDeviceList(const std::string &text, bool outputMode)
{
    static const std::regex pattern(
        R"(^\s*card\s+(\d+):\s*([^\s\[]+)\s*\[(.*?)\],\s*device\s+(\d+):\s*(.*?)\s*\[(.*?)\]\s*$)",
        std::regex::icase);

    std::vector<AudioDeviceOption> devices;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        std::smatch match;
        if (!std::regex_match(line, match, pattern))
            continue;

        const std::string cardNumber = trimAscii(match[1].str());
        const std::string cardId = trimAscii(match[2].str());
        const std::string cardLabel = trimAscii(match[3].str());
        const std::string deviceNumber = trimAscii(match[4].str());
        const std::string devicePrimaryLabel = trimAscii(match[5].str());
        const std::string deviceLabel = trimAscii(match[6].str());

        const std::string combined = toLowerAsciiCopy(
            trimAscii(cardId + " " + cardLabel + " " + devicePrimaryLabel + " " + deviceLabel));
        AudioDeviceOption device;
        device.usb = combined.find("usb") != std::string::npos;
        device.hdmi = combined.find("hdmi") != std::string::npos || combined.find("vc4") != std::string::npos;
        device.label = preferredHardwareAudioLabel(cardLabel, deviceLabel, cardId);
        if (device.label.empty())
            device.label = preferredHardwareAudioLabel(cardLabel, devicePrimaryLabel, cardId);

        if (outputMode && device.hdmi && !cardId.empty())
            device.id = "hdmi:CARD=" + cardId + ",DEV=" + deviceNumber;
        else
            device.id = "hw:" + cardNumber + "," + deviceNumber;

        devices.push_back(std::move(device));
    }

    return devices;
}

std::string preferredAudioDeviceLabel(const std::string &primaryName, const std::string &secondaryName)
{
    const std::string trimmedPrimary = trimAscii(primaryName);
    const std::string trimmedSecondary = trimAscii(secondaryName);
    if (trimmedSecondary.empty())
        return trimmedPrimary;

    const std::string lowerSecondary = toLowerAsciiCopy(trimmedSecondary);
    static const std::regex genericSubdevicePattern(R"(^(playback|capture)\s+\d+$)");
    const bool genericSecondary =
        std::regex_match(lowerSecondary, genericSubdevicePattern)
        || lowerSecondary == "playback"
        || lowerSecondary == "capture";
    if (genericSecondary && !trimmedPrimary.empty())
        return trimmedPrimary;

    return trimmedSecondary;
}

std::string normalizeAudioSelectionValue(const std::string &value, bool outputMode)
{
    const std::string normalized = trimAscii(value);
    const std::string lower = toLowerAsciiCopy(normalized);
    if (normalized.empty() || lower == "auto")
        return {};
    if (outputMode && lower == "none")
        return {};
    return normalized;
}

std::string canonicalAudioSelectionId(const std::string &value)
{
    const std::string normalized = trimAscii(value);
    const std::string lower = toLowerAsciiCopy(normalized);
    if (lower.rfind("plughw:", 0) == 0)
        return "hw:" + normalized.substr(7);
    return normalized;
}

std::string audioDeviceIdFromSelectionValue(const std::string &displayValue)
{
    const std::string normalized = normalizeAudioSelectionValue(displayValue, false);
    if (normalized.empty())
        return {};

    const std::string lower = toLowerAsciiCopy(normalized);
    if (lower.rfind("hdmi:", 0) == 0
        || lower.rfind("sysdefault:", 0) == 0
        || lower == "default"
        || lower.rfind("plughw:", 0) == 0) {
        return normalized;
    }

    static const std::regex pattern(R"(((?:plug)?hw:\d+,\d+))", std::regex::icase);
    std::smatch match;
    if (std::regex_search(normalized, match, pattern)) {
        const std::string deviceId = trimAscii(match.str(1));
        const std::string deviceLower = toLowerAsciiCopy(deviceId);
        if (deviceLower.rfind("hw:", 0) == 0)
            return "plughw:" + deviceId.substr(3);
        return deviceId;
    }

    return {};
}

std::string resolveAudioDeviceSelection(const std::string &selection,
                                        const std::vector<AudioDeviceOption> &options,
                                        bool outputMode)
{
    const std::string normalized = normalizeAudioSelectionValue(selection, outputMode);
    if (normalized.empty())
        return {};

    const std::string canonical = canonicalAudioSelectionId(normalized);
    for (const auto &device : options) {
        if (canonicalAudioSelectionId(device.id) == canonical)
            return device.id;
    }

    const std::string normalizedId = audioDeviceIdFromSelectionValue(normalized);
    if (!normalizedId.empty()) {
        const std::string normalizedCanonical = canonicalAudioSelectionId(normalizedId);
        for (const auto &device : options) {
            if (canonicalAudioSelectionId(device.id) == normalizedCanonical)
                return device.id;
        }
    }

    for (const auto &device : options) {
        if (normalized == device.label || normalized == device.displayLabel)
            return device.id;
    }

    return {};
}

std::vector<AudioDeviceOption> parseAlsaDeviceList(const std::string &text, bool outputMode)
{
    static const std::regex pattern(
        R"(^\s*(\d+)-(\d+):\s*(.*?)\s*:\s*(.*?)\s*:\s*(playback|capture)\s+\d+\s*$)");

    std::vector<AudioDeviceOption> devices;
    std::map<std::string, std::string> cardIds;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        std::smatch match;
        if (!std::regex_match(line, match, pattern))
            continue;

        const bool isPlayback = toLowerAsciiCopy(trimAscii(match[5].str())) == "playback";
        if (isPlayback != outputMode)
            continue;

        const std::string cardNumber = trimAscii(match[1].str());
        const std::string deviceNumber = trimAscii(match[2].str());
        const std::string primaryName = trimAscii(match[3].str());
        const std::string secondaryName = trimAscii(match[4].str());

        std::string cardId = cardIds[cardNumber];
        if (cardId.empty()) {
            cardId = readTextFileTrimmed(std::filesystem::path("/proc/asound") / ("card" + cardNumber) / "id");
            cardIds[cardNumber] = cardId;
        }

        const std::string combined = toLowerAsciiCopy(trimAscii(cardId + " " + primaryName + " " + secondaryName));
        AudioDeviceOption device;
        device.usb = combined.find("usb") != std::string::npos;
        device.hdmi = combined.find("hdmi") != std::string::npos || combined.find("vc4") != std::string::npos;
        device.label = preferredAudioDeviceLabel(primaryName, secondaryName);
        if (device.label.empty())
            device.label = !primaryName.empty() ? primaryName : cardId;

        if (outputMode && device.hdmi && !cardId.empty())
            device.id = "hdmi:CARD=" + cardId + ",DEV=" + deviceNumber;
        else
            device.id = "hw:" + cardNumber + "," + deviceNumber;

        devices.push_back(std::move(device));
    }

    return devices;
}

std::string friendlyOutputLabel(const AudioDeviceOption &device)
{
    if (!device.hdmi)
        return device.label;

    const std::string combined = toLowerAsciiCopy(device.id + " " + device.label);
    if (combined.find("hdmi1") != std::string::npos || combined.find("hdmi-1") != std::string::npos)
        return "HDMI 2";
    if (combined.find("hdmi0") != std::string::npos || combined.find("hdmi-0") != std::string::npos)
        return "HDMI 1";
    return "HDMI Output";
}

std::vector<AudioDeviceOption> formatAudioDeviceOptions(const std::vector<AudioDeviceOption> &devices,
                                                        bool outputMode)
{
    std::vector<AudioDeviceOption> filtered;
    std::set<std::string> seenIds;
    for (const auto &device : devices) {
        const bool keep = device.usb;
        if (!keep || !seenIds.insert(device.id).second)
            continue;

        AudioDeviceOption formatted = device;
        if (outputMode)
            formatted.label = friendlyOutputLabel(device);
        filtered.push_back(std::move(formatted));
    }

    std::map<std::string, int> labelCounts;
    for (const auto &device : filtered)
        labelCounts[device.label] += 1;

    std::map<std::string, int> labelIndex;
    for (auto &device : filtered) {
        const int total = labelCounts[device.label];
        const int index = ++labelIndex[device.label];
        device.displayLabel = total > 1
            ? device.label + " (" + std::to_string(index) + ")"
            : device.label;
    }

    if (outputMode) {
        AudioDeviceOption noneOption;
        noneOption.label = "None";
        noneOption.displayLabel = "None";
        filtered.insert(filtered.begin(), std::move(noneOption));
    }

    return filtered;
}

bool audioChannelRange(const std::string &selection, unsigned &first, unsigned &count)
{
    first = 1; count = 0;
    if (selection == "auto") return true;
    if (selection == "all") { count = 65535; return true; }
    const auto dash = selection.find('-');
    const auto start = parseIntegerValue(selection.substr(0, dash));
    const auto end = dash == std::string::npos ? start : parseIntegerValue(selection.substr(dash + 1));
    if (!start || !end || *start < 1 || *end < *start || *end > 32) return false;
    first = unsigned(*start); count = unsigned(*end - *start + 1);
    return true;
}

AudioRecordingOptions audioRecordingOptionsFromUiSettings(const SharedUiSettingsSnapshot &uiSettings,
                                                          const AudioDeviceSnapshot &audioDevices)
{
    AudioRecordingOptions options;
    options.inputVolume = static_cast<uint8_t>(std::clamp(uiSettings.inputVolume, 0, 100));
    options.outputVolume = static_cast<uint8_t>(std::clamp(uiSettings.headphoneVolume, 0, 100));
    options.sampleFormat = uiSettings.audioSampleFormat;
    options.sampleRate = uiSettings.audioSampleRate;
    unsigned first = 1, count = 0;
    if (!audioChannelRange(uiSettings.audioChannels, first, count)) first = 33;
    options.firstChannel = first;
    options.channels = count;

    const std::string resolvedInputSelection =
        resolveAudioDeviceSelection(uiSettings.audioInputDevice, audioDevices.inputOptions, false);
    const std::string resolvedOutputSelection =
        resolveAudioDeviceSelection(uiSettings.audioOutputDevice, audioDevices.outputOptions, true);
    options.inputDevice = audioDeviceIdFromSelectionValue(resolvedInputSelection);
    options.outputDevice = audioDeviceIdFromSelectionValue(resolvedOutputSelection);

    options.enabled = uiSettings.recordAudioEnabled && !options.inputDevice.empty();
    options.liveMonitoringEnabled =
        options.enabled
        && uiSettings.liveAudioMonitoringEnabled
        && !options.outputDevice.empty()
        && options.outputVolume > 0;

    if (!options.liveMonitoringEnabled)
        options.outputDevice.clear();
    return options;
}

AudioDeviceSnapshot detectAudioDevices()
{
    static std::mutex cacheMutex;
    static auto cacheTime = std::chrono::steady_clock::time_point{};
    static AudioDeviceSnapshot cachedSnapshot;

    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        if (cacheTime.time_since_epoch().count() != 0
            && (now - cacheTime) < std::chrono::seconds(2)) {
            return cachedSnapshot;
        }
    }

    AudioDeviceSnapshot snapshot;
    const ShellCommandResult inputList = runShellCommandCapture("arecord -l");
    const ShellCommandResult outputList = runShellCommandCapture("aplay -l");
    if (inputList.exitCode == 0)
        snapshot.inputOptions = formatAudioDeviceOptions(parseAlsaHardwareDeviceList(inputList.output, false), false);
    if (outputList.exitCode == 0)
        snapshot.outputOptions = formatAudioDeviceOptions(parseAlsaHardwareDeviceList(outputList.output, true), true);

    if (snapshot.inputOptions.empty() || snapshot.outputOptions.empty()) {
        const std::string pcmText = readTextFileTrimmed("/proc/asound/pcm");
        if (!pcmText.empty()) {
            if (snapshot.inputOptions.empty())
                snapshot.inputOptions = formatAudioDeviceOptions(parseAlsaDeviceList(pcmText, false), false);
            if (snapshot.outputOptions.empty())
                snapshot.outputOptions = formatAudioDeviceOptions(parseAlsaDeviceList(pcmText, true), true);
        }
    }

    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        cachedSnapshot = snapshot;
        cacheTime = now;
    }
    return snapshot;
}

std::string jsonAudioDeviceOptions(const std::vector<AudioDeviceOption> &options)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < options.size(); ++i) {
        if (i > 0)
            out << ',';
        out << "{"
            << "\"id\":\"" << escapeJson(options[i].id) << "\""
            << ",\"label\":\"" << escapeJson(options[i].displayLabel.empty() ? options[i].label : options[i].displayLabel) << "\""
            << "}";
    }
    out << ']';
    return out.str();
}

constexpr const char *kFanBlockStart = "# BEGIN APERTAR FAN MODE";
constexpr const char *kFanBlockEnd = "# END APERTAR FAN MODE";
constexpr const char *kBootConfigPath = "/boot/firmware/config.txt";

const std::vector<std::string> &availableTimeZones()
{
    static const std::vector<std::string> zones = []() {
        std::set<std::string> collected;
        for (const std::filesystem::path &path : {
                 std::filesystem::path("/usr/share/zoneinfo/zone1970.tab"),
                 std::filesystem::path("/usr/share/zoneinfo/zone.tab") }) {
            std::ifstream input(path);
            if (!input.is_open())
                continue;

            std::string line;
            while (std::getline(input, line)) {
                const std::string trimmed = trimAscii(line);
                if (trimmed.empty() || trimmed[0] == '#')
                    continue;

                const std::vector<std::string> parts = splitWhitespace(trimmed);
                if (parts.size() >= 3)
                    collected.insert(parts[2]);
            }
        }

        if (collected.empty()) {
            collected.insert("UTC");
            collected.insert("Europe/Bucharest");
            collected.insert("Europe/London");
            collected.insert("America/New_York");
            collected.insert("America/Los_Angeles");
            collected.insert("Asia/Tokyo");
        }

        return std::vector<std::string>(collected.begin(), collected.end());
    }();
    return zones;
}

std::string currentTimeZoneId()
{
    const std::string fromEtcTimezone = readTextFileTrimmed("/etc/timezone");
    if (!fromEtcTimezone.empty())
        return fromEtcTimezone;

    std::error_code ec;
    const std::filesystem::path symlinkPath = std::filesystem::read_symlink("/etc/localtime", ec);
    if (!ec) {
        const std::string value = symlinkPath.string();
        const size_t marker = value.find("zoneinfo/");
        if (marker != std::string::npos)
            return value.substr(marker + std::strlen("zoneinfo/"));
    }

    return "UTC";
}

std::string currentLocalDateTimeInputValue()
{
    const std::time_t now = std::time(nullptr);
    std::tm localTm{};
#if defined(_WIN32)
    localtime_s(&localTm, &now);
#else
    localtime_r(&now, &localTm);
#endif
    char buffer[32]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M", &localTm) == 0)
        return {};
    return buffer;
}

uint64_t currentLocalMillisecondsOfDay()
{
    const auto now = std::chrono::system_clock::now();
    const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t nowTime = std::chrono::system_clock::to_time_t(now);
    std::tm localTm{};
#if defined(_WIN32)
    localtime_s(&localTm, &nowTime);
#else
    localtime_r(&nowTime, &localTm);
#endif

    const uint64_t millisecondsPart = static_cast<uint64_t>(nowMs % 1000ll);
    return (((static_cast<uint64_t>(localTm.tm_hour) * 60ull
              + static_cast<uint64_t>(localTm.tm_min)) * 60ull
             + static_cast<uint64_t>(localTm.tm_sec)) * 1000ull)
           + millisecondsPart;
}

bool parseBooleanToken(const std::string &value, bool *parsedValue)
{
    if (!parsedValue)
        return false;

    std::string normalized = trimAscii(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });

    if (normalized == "true" || normalized == "yes" || normalized == "1") {
        *parsedValue = true;
        return true;
    }
    if (normalized == "false" || normalized == "no" || normalized == "0") {
        *parsedValue = false;
        return true;
    }

    return false;
}

bool timedatectlBoolProperty(const std::string &propertyName, bool *value)
{
    if (!value)
        return false;

    const ShellCommandResult result =
        runShellCommandCapture(timedatectlProgram() + " show -p "
                               + shellQuote(propertyName) + " --value");
    if (result.exitCode != 0)
        return false;

    return parseBooleanToken(result.output, value);
}

bool waitForTimedatectlNetworkSync(std::chrono::milliseconds timeout,
                                   std::chrono::milliseconds pollInterval = std::chrono::milliseconds(250))
{
    bool canNtp = false;
    if (timedatectlBoolProperty("CanNTP", &canNtp) && !canNtp)
        return false;

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        bool synced = false;
        if (timedatectlBoolProperty("NTPSynchronized", &synced) && synced)
            return true;
        std::this_thread::sleep_for(pollInterval);
    }

    bool synced = false;
    return timedatectlBoolProperty("NTPSynchronized", &synced) && synced;
}

bool hardwareClockDeviceAvailable()
{
    if (std::filesystem::exists("/dev/rtc")
        || std::filesystem::exists("/dev/rtc0"))
        return true;

    const std::filesystem::path rtcClassDir("/sys/class/rtc");
    std::error_code ec;
    if (!std::filesystem::is_directory(rtcClassDir, ec))
        return false;

    for (const auto &entry : std::filesystem::directory_iterator(rtcClassDir, ec)) {
        if (ec)
            break;
        const std::string name = entry.path().filename().string();
        if (name.rfind("rtc", 0) == 0)
            return true;
    }

    return false;
}

bool isMissingHardwareClockError(const std::string &errorMessage)
{
    std::string lower = errorMessage;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });

    return lower.find("cannot access the hardware clock via any known method") != std::string::npos
        || lower.find("no usable clock interface found") != std::string::npos
        || lower.find("no such file or directory") != std::string::npos;
}

bool syncHardwareClockIfAvailable(std::string *errorMessage)
{
    if (!hardwareClockDeviceAvailable())
        return true;

    std::string stepError;
    if (runShellCommand("sudo -n " + shellQuote(hwclockProgram()) + " --systohc --utc", &stepError))
        return true;

    if (isMissingHardwareClockError(stepError))
        return true;

    if (errorMessage)
        *errorMessage = stepError;
    return false;
}

std::string fanModeBlock(const std::string &mode)
{
    if (mode == "Auto")
        return {};

    std::ostringstream out;
    out << kFanBlockStart << '\n'
        << "# mode: " << mode << '\n'
        << "dtparam=cooling_fan=on\n";

    if (mode == "Silent") {
        out << "dtparam=fan_temp0=60000\n"
            << "dtparam=fan_temp0_hyst=5000\n"
            << "dtparam=fan_temp0_speed=90\n"
            << "dtparam=fan_temp1=70000\n"
            << "dtparam=fan_temp1_hyst=5000\n"
            << "dtparam=fan_temp1_speed=140\n"
            << "dtparam=fan_temp2=77500\n"
            << "dtparam=fan_temp2_hyst=4000\n"
            << "dtparam=fan_temp2_speed=190\n"
            << "dtparam=fan_temp3=82000\n"
            << "dtparam=fan_temp3_hyst=3000\n"
            << "dtparam=fan_temp3_speed=255\n";
    } else if (mode == "Full Blast") {
        out << "dtparam=fan_temp0=0\n"
            << "dtparam=fan_temp0_hyst=0\n"
            << "dtparam=fan_temp0_speed=255\n"
            << "dtparam=fan_temp1=1000\n"
            << "dtparam=fan_temp1_hyst=0\n"
            << "dtparam=fan_temp1_speed=255\n"
            << "dtparam=fan_temp2=2000\n"
            << "dtparam=fan_temp2_hyst=0\n"
            << "dtparam=fan_temp2_speed=255\n"
            << "dtparam=fan_temp3=3000\n"
            << "dtparam=fan_temp3_hyst=0\n"
            << "dtparam=fan_temp3_speed=255\n";
    }

    out << kFanBlockEnd << '\n';
    return out.str();
}

std::string stripManagedFanBlock(std::string text)
{
    const size_t start = text.find(kFanBlockStart);
    if (start == std::string::npos)
        return text;

    size_t end = text.find(kFanBlockEnd, start);
    if (end == std::string::npos)
        return text;

    end += std::strlen(kFanBlockEnd);
    while (end < text.size() && (text[end] == '\n' || text[end] == '\r'))
        ++end;

    text.erase(start, end - start);
    while (text.find("\n\n\n") != std::string::npos)
        text.replace(text.find("\n\n\n"), 3, "\n\n");
    return text;
}

std::string detectManagedFanMode(const std::string &text)
{
    const size_t start = text.find(kFanBlockStart);
    if (start == std::string::npos)
        return "Auto";

    const size_t end = text.find(kFanBlockEnd, start);
    const std::string block = end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
    if (block.find("# mode: Silent") != std::string::npos)
        return "Silent";
    if (block.find("# mode: Full Blast") != std::string::npos)
        return "Full Blast";
    return "Auto";
}

constexpr const char *kBootConfigHelper = "/usr/local/libexec/apertar-boot-config";

// config.txt, or the copy APERTAR_BOOT_CONFIG names (a dev machine, a test). The root helper only ever writes the real one.
std::filesystem::path bootConfigPath()
{
    if (const char *path = std::getenv("APERTAR_BOOT_CONFIG"); path && *path)
        return path;
    return kBootConfigPath;
}

// APERTAR_BOOT_CONFIG_TEXT=on: the card may save config.txt as text typed by hand (Edit file, the text field). Off, as in
// 1.6.0, Core writes only the lines its own controls generate, so nobody who can reach the WebUI can hand it a file to
// install as root. Read from Core's environment, so it is set over ssh only, as APERTAR_SCRIPT_PATHS=ssh.
bool bootConfigTextEnabled()
{
    const char *value = std::getenv("APERTAR_BOOT_CONFIG_TEXT");
    return value && std::string(value) == "on";
}

bool fsyncPath(const std::filesystem::path &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

// Replace config.txt with `text`, the previous file kept as config.txt.apertar.bak. In order: a direct write when Core
// may write there itself (root, or an APERTAR_BOOT_CONFIG copy); the root helper apertar-boot-config (text on stdin, no
// arguments, see scripts/); then `sudo -n install`, the route the fan mode always used. `how` names the one that wrote;
// `permissionDenied` is set when nothing was allowed to.
bool writeBootConfigText(const std::string &text, std::string *errorMessage, std::string *how = nullptr,
                         bool *permissionDenied = nullptr)
{
    const std::filesystem::path dest = bootConfigPath();
    const std::filesystem::path dir = dest.has_parent_path() ? dest.parent_path() : std::filesystem::path(".");
    const std::filesystem::path backup = dest.string() + ".apertar.bak";
    auto fail = [&](const std::string &message, bool denied = false) {
        if (errorMessage)
            *errorMessage = message;
        if (permissionDenied)
            *permissionDenied = denied;
        return false;
    };

    if (::access(dest.c_str(), W_OK) == 0 && ::access(dir.c_str(), W_OK) == 0) {
        std::error_code ec;
        std::filesystem::copy_file(dest, backup, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec)
            return fail("Could not back up " + dest.string() + ": " + ec.message());
        const std::filesystem::path temp = dir / (".config.txt.apertar-" + std::to_string(::getpid()) + ".tmp");
        if (!writeTextFileRaw(temp, text) || !fsyncPath(temp)) {
            std::filesystem::remove(temp, ec);
            return fail("Could not write " + temp.string() + ".");
        }
        std::filesystem::rename(temp, dest, ec);
        if (ec) {
            std::error_code ignored;
            std::filesystem::remove(temp, ignored);
            return fail("Could not replace " + dest.string() + ": " + ec.message());
        }
        fsyncPath(dir);
        if (how)
            *how = "direct";
        return true;
    }
    if (dest != std::filesystem::path(kBootConfigPath))
        return fail("Cannot write " + dest.string() + " (APERTAR_BOOT_CONFIG): permission denied.", true);

    const std::filesystem::path staged = std::filesystem::temp_directory_path() /
        ("apertar-boot-config-" + std::to_string(::getpid()) + ".txt");
    if (!writeTextFileRaw(staged, text))
        return fail("Could not prepare the config.txt update.");
    struct RemoveStaged {
        std::filesystem::path path;
        ~RemoveStaged() { std::error_code ec; std::filesystem::remove(path, ec); }
    } removeStaged{staged};

    if (::access(kBootConfigHelper, X_OK) == 0) {
        const ShellCommandResult helper = runShellCommandCapture(
            "sudo -n " + shellQuote(kBootConfigHelper) + " < " + shellQuote(staged.string()));
        if (helper.exitCode == 0) {
            if (how)
                *how = "helper";
            return true;
        }
        // The helper ran and said no (bad input, a failed write): that is the answer. Only a sudo refusal falls through.
        if (helper.output.find("apertar-boot-config:") != std::string::npos)
            return fail(helper.output);
    }

    std::string installError;
    std::string backupError;
    runShellCommand("sudo -n install -m 644 " + shellQuote(dest.string()) + " " + shellQuote(backup.string()), &backupError);
    if (runShellCommand("sudo -n install -m 644 " + shellQuote(staged.string()) + " " + shellQuote(dest.string()), &installError)) {
        if (how)
            *how = "install";
        return true;
    }
    std::string lower = installError;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (lower.find("password") != std::string::npos || lower.find("permission denied") != std::string::npos ||
        lower.find("not allowed") != std::string::npos)
        return fail("Writing config.txt needs root. Install the helper: sudo install -m 0755 -o root -g root "
                    "~/ApertarCore/scripts/apertar-boot-config /usr/local/libexec/apertar-boot-config, then "
                    "sudo install -m 0440 ~/ApertarCore/config/apertar-boot-config.sudoers /etc/sudoers.d/apertar-boot-config.",
                    true);
    return fail(installError.empty() ? "Could not update /boot/firmware/config.txt." : installError);
}

std::string currentFanMode()
{
    const std::string config = readTextFileRaw(bootConfigPath());
    if (config.empty())
        return "Auto";
    return detectManagedFanMode(config);
}

bool applyFanMode(const std::string &mode, std::string *errorMessage)
{
    if (mode != "Silent" && mode != "Auto" && mode != "Full Blast") {
        if (errorMessage)
            *errorMessage = "Unknown fan mode selected.";
        return false;
    }

    const std::string existing = readTextFileRaw(bootConfigPath());
    if (existing.empty()) {
        if (errorMessage)
            *errorMessage = "Could not read /boot/firmware/config.txt.";
        return false;
    }

    std::string updated = trimAscii(stripManagedFanBlock(existing));
    if (!updated.empty())
        updated += "\n\n";
    updated += fanModeBlock(mode);

    std::string writeError;
    bool denied = false;
    if (writeBootConfigText(updated, &writeError, nullptr, &denied))
        return true;
    if (errorMessage)
        *errorMessage = denied ? "Changing the fan mode needs sudo permission."
                               : (writeError.empty() ? "Could not update the fan mode configuration." : writeError);
    return false;
}

// ---- Boot config card (System pane): config.txt read and edited in place, see hardware/BootConfigText.hpp ----

// One device-tree file, from the paths RecordingCapabilities tries in the same order.
std::string readDeviceTreeFile(const std::string &name)
{
    for (const char *base : {"/sys/firmware/devicetree/base/", "/proc/device-tree/"}) {
        std::string text = readTextFileRaw(base + name);
        if (!text.empty())
            return text;
    }
    return {};
}

bootconf::Facts bootConfigFacts()
{
    bootconf::Facts facts;
    std::string compatible = readDeviceTreeFile("compatible");
    // A dev host has no device tree: with APERTAR_BOOT_CONFIG naming a copy, the copy is read as a Pi 5's. Nowhere else.
    if (compatible.empty() && bootConfigPath() != std::filesystem::path(kBootConfigPath))
        compatible = std::string("brcm,bcm2712\0", 13);
    facts.board = bootconf::boardFromDeviceTree(compatible, readDeviceTreeFile("model"));
    std::set<std::string> names;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(bootConfigPath().parent_path() / "overlays", ec))
        if (entry.path().extension() == ".dtbo")
            names.insert(bootconf::lower(entry.path().stem().string()));
    // The sensor overlays whose installed .dtbo has the cef168-other-port parameter (its name is in the strings block).
    if (!names.empty()) {
        std::set<std::string> otherPort;
        for (const std::string &name : bootconf::cef168Sensors()) {
            if (!names.count(name))
                continue;
            std::ifstream dtbo(bootConfigPath().parent_path() / "overlays" / (name + ".dtbo"), std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(dtbo)), std::istreambuf_iterator<char>());
            if (bytes.find("cef168-other-port") != std::string::npos)
                otherPort.insert(name);
        }
        facts.otherPortOverlays = std::move(otherPort);
    }
    if (!names.empty())
        facts.overlays = std::move(names);
    return facts;
}

std::string bootConfigJson(const std::string &text, const bootconf::Facts &facts)
{
    const std::filesystem::path path = bootConfigPath();
    bootconf::State state = bootconf::readState(bootconf::parseDocument(text, facts.board), facts.board);
    const bool readable = !text.empty();
    if (!readable) {
        state.editable = false;
        state.problem = "Could not read " + path.string() + ".";
    }
    std::error_code ec;
    const std::string backup = path.string() + ".apertar.bak";
    return "{\"path\":" + bootconf::jsonString(path.string()) + ",\"readable\":" + (readable ? "true" : "false") +
           ",\"revision\":" + bootconf::jsonString(bootconf::revisionOf(text)) +
           ",\"helper\":" + (::access(kBootConfigHelper, X_OK) == 0 ? "true" : "false") +
           ",\"text_editable\":" + (bootConfigTextEnabled() ? "true" : "false") +
           ",\"backup_path\":" + bootconf::jsonString(std::filesystem::exists(backup, ec) ? backup : std::string()) +
           ",\"state\":" + bootconf::stateJson(state, facts) +
           ",\"text\":" + bootconf::jsonString(text) + "}";
}

// A switch that decides whether a file is written: true or 1, false or 0, nothing else.
std::optional<bool> boolFieldValue(const std::string &value)
{
    if (value == "true" || value == "1")
        return true;
    if (value == "false" || value == "0")
        return false;
    return std::nullopt;
}

// Fields: cam0_sensor, cam1_sensor, cam0_link_frequency, cam1_link_frequency (Hz or null), i2c, i2s, spi, audio, rp1,
// display, cef168 (same or other: the Pinefeat on the sensor's connector or the free one). A field left out is left
// as config.txt has it. (text, the hand-edited file, is read by bootConfigSet.)
bool bootConfigRequestFrom(const ControlCommand &command, bootconf::Request *request, std::string *error)
{
    for (const std::string port : {"cam0", "cam1"}) {
        if (const auto sensor = command.string(port + "_sensor"))
            request->sensors[port] = *sensor;
        if (const auto link = command.string(port + "_link_frequency")) {
            if (link->empty() || *link == "null") {
                request->linkFrequencies[port] = std::nullopt;
            } else if (const auto hz = bootconf::parseHz(*link)) {
                request->linkFrequencies[port] = *hz;
            } else {
                *error = port + "_link_frequency must be a whole number of Hz, or null for the sensor's default.";
                return false;
            }
        }
    }
    std::vector<std::string> keys;
    for (const auto &toggle : bootconf::toggles())
        keys.emplace_back(toggle.key);
    keys.emplace_back("rp1");
    for (const auto &key : keys) {
        const auto text = command.string(key);
        if (!text)
            continue;
        const auto value = boolFieldValue(*text);
        if (!value) {
            *error = key + " must be true or false.";
            return false;
        }
        if (key == "rp1")
            request->rp1 = *value;
        else
            request->toggles[key] = *value;
    }
    if (const auto display = command.string("display"))
        request->display = *display;
    if (const auto lens = command.string("cef168"))
        request->cef168 = *lens;
    return true;
}

// GET /api/boot-config: read only, no lock (the command that writes holds commandMutex_), as GET /api/config.
std::string bootConfigGet()
{
    const bootconf::Facts facts = bootConfigFacts();
    return okReply(-1, "\"boot_config\":" + bootConfigJson(readTextFileRaw(bootConfigPath()), facts));
}

// set_boot_config. dry_run=true answers what would change without writing (the card's review). A save carries the
// revision it was made against; a display change needs confirm_display=true (the DPI guard).
std::string bootConfigSet(const ControlCommand &command)
{
    const std::optional<std::string> revision = command.string("revision");
    if (command.string("text") && !bootConfigTextEnabled())
        return errorReply(command.id, "Edit config.txt as text over ssh.");
    bootconf::Request request;
    std::string error;
    if (!bootConfigRequestFrom(command, &request, &error))
        return errorReply(command.id, error);
    const auto dryRunValue = boolFieldValue(command.string("dry_run").value_or("false"));
    const auto confirmDisplayValue = boolFieldValue(command.string("confirm_display").value_or("false"));
    if (!dryRunValue || !confirmDisplayValue)
        return errorReply(command.id, std::string(dryRunValue ? "confirm_display" : "dry_run") + " must be true or false.");
    const bool dryRun = *dryRunValue;
    const bool confirmDisplay = *confirmDisplayValue;

    const bootconf::Facts facts = bootConfigFacts();
    const std::filesystem::path path = bootConfigPath();
    const std::string text = readTextFileRaw(path);
    if (text.empty())
        return errorReply(command.id, "Could not read " + path.string() + ".");
    const std::string current = bootconf::revisionOf(text);
    if (!dryRun) {
        if (revision && *revision != current)
            return errorReply(command.id,
                              "config.txt changed since the card loaded it (the fan mode, or an edit by hand). "
                              "Reload the card and choose again.");
    }

    // text: the file as the operator edited it on the card. The card's choices go on top of that text, and the result
    // is reviewed against the file on disk, so a hand edit gets the same review, display tick and read-back as a choice.
    const std::optional<std::string> edited = command.string("text");
    if (edited) {
        const std::string problem = bootconf::textProblem(*edited);
        if (!problem.empty())
            return errorReply(command.id, problem);
    }
    bootconf::ApplyResult result = bootconf::applyRequest(edited ? *edited : text, request, facts);
    if (!result.ok)
        return errorReply(command.id, result.error);
    if (edited) {
        result.before = bootconf::readState(bootconf::parseDocument(text, facts.board), facts.board);
        result.changes = bootconf::lineChanges(text, result.text);
        result.displayChanged = bootconf::displayDiffers(result.before, result.after);
    }
    const std::string body = "\"changes\":" + bootconf::changesJson(result.changes) +
        ",\"display_changed\":" + (result.displayChanged ? "true" : "false") +
        ",\"text\":" + bootconf::jsonString(result.text) + ",\"state\":" + bootconf::stateJson(result.after, facts);
    if (dryRun)
        return okReply(command.id, "\"written\":false,\"dry_run\":true," + body + ",\"revision\":" + bootconf::jsonString(current));
    if (result.displayChanged && !confirmDisplay)
        return errorReply(command.id,
                          "This changes the display overlays. A DPI panel that is the camera's single screen stays dark "
                          "after the reboot without them, and with them GPIO 0-27 (I2C bus 1 included) belong to the panel. "
                          "Send confirm_display=true to save anyway.");
    if (result.changes.empty())
        return okReply(command.id, "\"written\":false," + body + ",\"revision\":" + bootconf::jsonString(current));

    std::string how;
    bool denied = false;
    if (!writeBootConfigText(result.text, &error, &how, &denied))
        return errorReply(command.id, error);
    std::cerr << "ApertarCore boot config: wrote " << path.string() << " (" << result.changes.size()
              << " line(s), via " << how << "); takes effect at the next reboot\n";
    return okReply(command.id, "\"written\":true,\"via\":" + bootconf::jsonString(how) + "," + body +
                                   ",\"revision\":" + bootconf::jsonString(bootconf::revisionOf(readTextFileRaw(path))) +
                                   ",\"reboot_required\":true");
}

std::string normalizedPowerError(const std::string &errorMessage)
{
    std::string normalized = trimAscii(errorMessage);
    std::string lower = normalized;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });

    if (lower.find("multiple-sessions") != std::string::npos ||
        lower.find("authentication is required") != std::string::npos ||
        lower.find("interactive authentication required") != std::string::npos ||
        lower.find("access denied") != std::string::npos ||
        lower.find("a password is required") != std::string::npos ||
        lower.find("sudo") != std::string::npos) {
        return "Shutdown needs a passwordless sudo rule for systemctl or a polkit rule that allows power off with multiple sessions.";
    }

    return normalized.empty()
        ? "Permission denied or system power control is unavailable."
        : normalized;
}

bool invokeSystemPowerAction(const std::string &action, std::string *errorMessage)
{
    std::string commandError;
    if (runShellCommand("sudo -n systemctl --no-ask-password " + shellQuote(action), &commandError))
        return true;
    if (runShellCommand("systemctl --no-ask-password " + shellQuote(action), &commandError))
        return true;

    if (errorMessage)
        *errorMessage = normalizedPowerError(commandError);
    return false;
}

bool applyDateTimeSettings(int year,
                           int month,
                           int day,
                           int hour,
                           int minute,
                           const std::string &timeZone,
                           std::string *errorMessage)
{
    if (year < 2000 || year > 2099 || month < 1 || month > 12 ||
        day < 1 || day > 31 || hour < 0 || hour > 23 || minute < 0 || minute > 59) {
        if (errorMessage)
            *errorMessage = "The selected date or time is invalid.";
        return false;
    }

    std::ostringstream dateTime;
    dateTime << std::setfill('0')
             << std::setw(4) << year << '-'
             << std::setw(2) << month << '-'
             << std::setw(2) << day << ' '
             << std::setw(2) << hour << ':'
             << std::setw(2) << minute << ":00";

    std::string stepError;
    if (!runShellCommand("sudo -n " + shellQuote(timedatectlProgram()) + " set-ntp false", &stepError)) {
        if (errorMessage)
            *errorMessage = stepError.empty() ? "Could not disable automatic network time." : stepError;
        return false;
    }

    if (!runShellCommand("sudo -n " + shellQuote(timedatectlProgram()) + " set-timezone "
                         + shellQuote(timeZone), &stepError)) {
        if (errorMessage)
            *errorMessage = stepError.empty() ? "Could not update the system timezone." : stepError;
        return false;
    }

    if (!runShellCommand("sudo -n " + shellQuote(timedatectlProgram()) + " set-time "
                         + shellQuote(dateTime.str()), &stepError)) {
        if (errorMessage)
            *errorMessage = stepError.empty() ? "Could not update the system clock." : stepError;
        return false;
    }

    if (!syncHardwareClockIfAvailable(&stepError)) {
        if (errorMessage)
            *errorMessage = stepError.empty()
                ? "The system time changed, but writing it to the RTC failed."
                : stepError;
        return false;
    }

    return true;
}

bool applyTimeZoneSettings(const std::string &timeZone,
                           bool *networkTimeSynced,
                           std::string *errorMessage)
{
    if (networkTimeSynced)
        *networkTimeSynced = false;

    if (trimAscii(timeZone).empty()) {
        if (errorMessage)
            *errorMessage = "A timezone must be selected.";
        return false;
    }

    std::string stepError;
    if (!runShellCommand("sudo -n " + shellQuote(timedatectlProgram()) + " set-timezone "
                         + shellQuote(timeZone), &stepError)) {
        if (errorMessage)
            *errorMessage = stepError.empty() ? "Could not update the system timezone." : stepError;
        return false;
    }

    stepError.clear();
    runShellCommand("sudo -n " + shellQuote(timedatectlProgram()) + " set-ntp true", &stepError);

    const bool synced = waitForTimedatectlNetworkSync(std::chrono::milliseconds(2500));
    if (networkTimeSynced)
        *networkTimeSynced = synced;

    if (!synced)
        return true;

    if (!syncHardwareClockIfAvailable(&stepError)) {
        if (errorMessage)
            *errorMessage = stepError.empty()
                ? "The system clock synced, but writing it to the RTC failed."
                : stepError;
        return false;
    }

    return true;
}

std::string parentDriveForDevice(const std::string &devicePath)
{
    if (devicePath.rfind("/dev/", 0) != 0)
        return {};

    const ShellCommandResult result =
        runShellCommandCapture("lsblk -no PKNAME " + shellQuote(devicePath));
    const std::string parentName = trimAscii(result.output);
    if (result.exitCode != 0 || parentName.empty())
        return {};
    return "/dev/" + parentName;
}

std::string pciAddressForDevice(const std::string &devicePath)
{
    if (devicePath.rfind("/dev/", 0) != 0)
        return {};

    const ShellCommandResult result =
        runShellCommandCapture("udevadm info -q path -n " + shellQuote(devicePath));
    if (result.exitCode != 0 || result.output.empty())
        return {};

    const std::regex pciPattern(R"((\d{4}:\d{2}:\d{2}\.\d))");
    std::sregex_iterator it(result.output.begin(), result.output.end(), pciPattern);
    std::sregex_iterator end;
    std::string lastMatch;
    while (it != end) {
        lastMatch = (*it)[1].str();
        ++it;
    }
    return lastMatch;
}

void flushMediaPath(const std::string &mountPath, const std::string &devicePath)
{
    std::string ignoredError;
    if (!runShellCommand("sync -f " + shellQuote(mountPath), &ignoredError))
        runShellCommand("sync", nullptr);

    if (devicePath.rfind("/dev/", 0) == 0) {
        runShellCommand("sudo -n blockdev --flushbufs " + shellQuote(devicePath), nullptr);
    }
}

bool detachNvmeController(const std::string &devicePath, std::string *errorMessage)
{
    const std::string pciAddress = pciAddressForDevice(devicePath);
    if (pciAddress.empty()) {
        if (errorMessage)
            *errorMessage = "Media was unmounted, but the NVMe controller path could not be resolved.";
        return false;
    }

    const std::string removePath = "/sys/bus/pci/devices/" + pciAddress + "/remove";
    if (!std::filesystem::exists(removePath)) {
        if (errorMessage)
            *errorMessage = "Media was unmounted, but the NVMe controller remove path was not found.";
        return false;
    }

    if (!runShellCommand("sudo -n sh -c " + shellQuote("echo 1 > " + removePath), errorMessage))
        return false;

    runShellCommand("udevadm settle", nullptr);
    return true;
}

bool startNvmeReinsertWatcherAtPath(const std::string &mountPath, std::string *errorMessage)
{
    static const std::string helperScript = R"PY(
import configparser
import os
import pwd
import re
import smbus
import subprocess
import time

I2C_BUS = 10
I2C_ADDR = 0x34
CFE_HAT_ENABLED = True
MOUNT_PATH = os.environ.get("APERTAR_MEDIA_ROOT", "/media/RAW")
PCIE_CONTROLLER = "1000110000.pcie"

def hardware_config_candidate_paths():
    candidates = []
    seen = set()

    def add_candidate(path):
        if not path or path in seen:
            return
        seen.add(path)
        candidates.append(path)

    add_candidate(os.environ.get("APERTAR_HARDWARE_CONFIG"))
    add_candidate("/home/pi/apertar-hardware.conf")
    add_candidate("/boot/firmware/apertar-hardware.conf")
    add_candidate("/boot/apertar-hardware.conf")
    return candidates

def parse_config_int(raw_value, default_value):
    if raw_value is None:
        return default_value
    value = str(raw_value).strip()
    if not value:
        return default_value
    try:
        return int(value, 0)
    except ValueError:
        return default_value

def parse_config_bool(raw_value, default_value):
    if raw_value is None:
        return default_value
    value = str(raw_value).split("#", 1)[0].split(";", 1)[0].strip().lower()
    if value in ("1", "true", "yes", "on", "enabled"):
        return True
    if value in ("0", "false", "no", "off", "disabled"):
        return False
    return default_value

def load_hardware_config():
    global I2C_BUS, I2C_ADDR, CFE_HAT_ENABLED, MOUNT_PATH, PCIE_CONTROLLER

    parser = configparser.ConfigParser()
    parser.optionxform = str.lower

    config_path = next((path for path in hardware_config_candidate_paths() if path and os.path.isfile(path)), None)
    if not config_path:
        return

    try:
        parser.read(config_path)
    except OSError:
        return

    if parser.has_section("cfexpress_hat"):
        section = parser["cfexpress_hat"]
        CFE_HAT_ENABLED = parse_config_bool(section.get("enabled"), CFE_HAT_ENABLED)
        I2C_BUS = parse_config_int(section.get("bus", section.get("channel", section.get("i2c_bus"))), I2C_BUS)
        I2C_ADDR = parse_config_int(section.get("address", section.get("addr")), I2C_ADDR)

    if parser.has_section("storage"):
        section = parser["storage"]
        if "APERTAR_MEDIA_ROOT" not in os.environ:
            mount_path = section.get("mount_path", "").strip()
            if mount_path:
                MOUNT_PATH = mount_path
        pcie_controller = section.get("pcie_controller", "").strip()
        if pcie_controller:
            PCIE_CONTROLLER = pcie_controller

def run_command(arguments):
    return subprocess.run(arguments, text=True, capture_output=True, check=False)

def run_privileged_command(arguments):
    if os.geteuid() == 0:
        return run_command(arguments)
    return run_command(["sudo", "-n", *arguments])

def write_privileged_file(path, value):
    if os.geteuid() == 0:
        try:
            with open(path, "w", encoding="utf-8") as handle:
                handle.write(str(value))
            return True
        except OSError:
            return False

    return run_command(["sudo", "-n", "sh", "-c", f"echo {value} > {path}"]).returncode == 0

def read_insert_state(bus, timeout_seconds=0.5, default_state=True):
    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline:
        try:
            data = bus.read_byte(I2C_ADDR)
        except OSError:
            time.sleep(0.1)
            continue
        if data != 0x69:
            return (data & 0x01) == 0x01
        time.sleep(0.1)
    return default_state

def get_filesystem_type(device_path):
    try:
        result = run_privileged_command(["blkid", "-s", "TYPE", "-o", "value", device_path])
        if result.returncode == 0:
            return result.stdout.strip()
    except Exception:
        pass
    return None

def find_nvme_partition():
    try:
        output = subprocess.check_output(
            "lsblk -rno NAME,TYPE | awk '$2==\"part\" && $1 ~ /^nvme[0-9]+n[0-9]+p[0-9]+$/ {print $1}'",
            shell=True,
            text=True
        ).strip().splitlines()
        if not output:
            return None

        def sort_key(name):
            match = re.search(r"nvme(\d+)n(\d+)p(\d+)$", name)
            if match:
                return tuple(map(int, match.groups()))
            return (9999, 9999, 9999)

        output.sort(key=sort_key)
        return "/dev/" + output[-1]
    except Exception:
        return None

def wait_for_nvme_partition(timeout_seconds=3.0, interval_seconds=0.15):
    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline:
        device_path = find_nvme_partition()
        if device_path:
            return device_path
        time.sleep(interval_seconds)
    return None

def mount_partition(device_path):
    fs_type = get_filesystem_type(device_path)
    if not fs_type:
        return False

    if run_privileged_command(["mkdir", "-p", MOUNT_PATH]).returncode != 0:
        return False

    if fs_type == "ntfs":
        command = ["mount", "-t", "ntfs3", "-o", "uid=1000,gid=1000,umask=0002,noatime", device_path, MOUNT_PATH]
    elif fs_type == "ext4":
        command = ["mount", "-t", "ext4", "-o", "noatime", device_path, MOUNT_PATH]
    elif fs_type == "exfat":
        command = ["mount", "-t", "exfat", "-o", "uid=1000,gid=1000,umask=0002,noatime", device_path, MOUNT_PATH]
    else:
        return False

    return run_privileged_command(command).returncode == 0

def reset_pcie_controller():
    controller_path = f"/sys/bus/platform/drivers/brcm-pcie/{PCIE_CONTROLLER}"
    if os.path.exists(controller_path):
        write_privileged_file("/sys/bus/platform/drivers/brcm-pcie/unbind", PCIE_CONTROLLER)

    write_privileged_file("/sys/bus/platform/drivers/brcm-pcie/bind", PCIE_CONTROLLER)
    if wait_for_nvme_partition(timeout_seconds=2.0):
        return

    write_privileged_file("/sys/bus/pci/rescan", 1)
    wait_for_nvme_partition(timeout_seconds=3.0)
    run_command(["udevadm", "settle"])

load_hardware_config()
if not CFE_HAT_ENABLED:
    raise SystemExit(0)
bus = smbus.SMBus(I2C_BUS)

for _ in range(600):
    if read_insert_state(bus):
        break
    time.sleep(0.1)
else:
    raise SystemExit(0)

for _ in range(600):
    if not read_insert_state(bus):
        break
    time.sleep(0.1)
else:
    raise SystemExit(0)

reset_pcie_controller()

device_path = find_nvme_partition() or wait_for_nvme_partition(timeout_seconds=3.0)
if device_path and mount_partition(device_path):
    raise SystemExit(0)
)PY";

    const std::string command = "APERTAR_MEDIA_ROOT=" + shellQuote(mountPath)
        + " python3 -c " + shellQuote(helperScript) + " >/dev/null 2>&1 &";
    if (runShellCommand(command, nullptr))
        return true;

    if (errorMessage)
        *errorMessage = "Media was ejected, but the automatic remount watcher could not be started.";
    return false;
}

bool mountDeviceAtMediaPath(const std::string &devicePath,
                            const std::string &mountPath,
                            const std::string &filesystemType,
                            std::string *errorMessage)
{
    if (!runShellCommand("sudo -n mkdir -p " + shellQuote(mountPath), errorMessage))
        return false;

    std::string fsType = lowerAscii(trimAscii(filesystemType));
    std::string mountType = fsType;
    std::string options;

    // noatime everywhere: a DNG per frame must not cost an inode update per read.
    if (fsType == "ntfs") {
        mountType = "ntfs3";
        options = "uid=1000,gid=1000,umask=0002,noatime";
    } else if (fsType == "exfat" || fsType == "vfat" || fsType == "fat32" || fsType == "fat" || fsType == "msdos") {
        options = "uid=1000,gid=1000,umask=0002,noatime";
    } else {
        options = "noatime";
    }

    std::string command = "sudo -n mount";
    if (!mountType.empty())
        command += " -t " + shellQuote(mountType);
    if (!options.empty())
        command += " -o " + shellQuote(options);
    command += " " + shellQuote(devicePath) + " " + shellQuote(mountPath);

    if (fsType == "ntfs") {
        std::string ntfs3Error;
        if (runShellCommand(command, &ntfs3Error))
            return true;

        std::string fallbackCommand =
            "sudo -n mount -t ntfs-3g -o " + shellQuote(options)
            + " " + shellQuote(devicePath) + " " + shellQuote(mountPath);
        if (runShellCommand(fallbackCommand, errorMessage))
            return true;

        if (errorMessage && errorMessage->empty())
            *errorMessage = ntfs3Error;
        return false;
    }

    return runShellCommand(command, errorMessage);
}

bool mountFormattedDeviceAtPath(const std::string &devicePath,
                                const std::string &mountPath,
                                const std::string &filesystemType,
                                std::string *errorMessage)
{
    return mountDeviceAtMediaPath(devicePath, mountPath, filesystemType, errorMessage);
}

bool mountMediaDeviceAtPath(const std::string &devicePath,
                            const std::string &mountPath,
                            std::string *errorMessage)
{
    const std::string normalizedDevicePath = trimAscii(devicePath);
    if (isMountedPath(mountPath)) {
        if (errorMessage)
            *errorMessage = "Eject the currently mounted media before mounting another drive.";
        return false;
    }
    if (normalizedDevicePath.rfind("/dev/", 0) != 0) {
        if (errorMessage)
            *errorMessage = "Select a valid drive to mount.";
        return false;
    }
    std::string fsType;
    const std::vector<MediaDriveCandidate> candidates = scanMountableMediaDrives(mountPath, true);
    for (const MediaDriveCandidate &candidate : candidates) {
        if (candidate.devicePath == normalizedDevicePath) {
            fsType = candidate.filesystemType;
            break;
        }
    }

    if (fsType.empty()) {
        if (errorMessage)
            *errorMessage = "That drive is not available for camera media mounting.";
        return false;
    }

    std::string commandError;
    if (mountDeviceAtMediaPath(normalizedDevicePath, mountPath, fsType, &commandError)) {
        clearEjectIntent(normalizedDevicePath);
        scanMountableMediaDrives(mountPath, true);
        return true;
    }

    const std::string lower = lowerAscii(commandError);
    if (errorMessage) {
        if (lower.find("password") != std::string::npos ||
            lower.find("permission denied") != std::string::npos ||
            lower.find("not allowed") != std::string::npos) {
            *errorMessage = "Mounting this drive needs sudo permission for mkdir and mount.";
        } else if (lower.find("unknown filesystem") != std::string::npos ||
                   lower.find("wrong fs type") != std::string::npos ||
                   lower.find("bad option") != std::string::npos) {
            *errorMessage = "The selected drive format is not supported by this Pi image.";
        } else {
            *errorMessage = commandError.empty() ? "The selected drive could not be mounted." : commandError;
        }
    }
    return false;
}

bool ejectMediaAtPath(const std::string &mountPath, std::string *errorMessage)
{
    const std::string devicePath = mountedDeviceForPath(mountPath);
    if (devicePath.empty()) {
        if (errorMessage)
            *errorMessage = "No media is currently mounted.";
        return false;
    }

    // Tell the automounter this unmount is deliberate before the kernel's udev
    // "change" event can make it remount the drive (Cinemate f01b6cd).
    std::string intentError;
    if (!writeEjectIntent(devicePath, &intentError))
        std::cerr << "ApertarCore media: eject intent not recorded (" << intentError
                  << "); an automounter may remount the drive\n";
    flushMediaPath(mountPath, devicePath);
    const bool isNvme = devicePath.rfind("/dev/nvme", 0) == 0;
    bool unmounted = false;
    std::string commandError;

    if (devicePath.rfind("/dev/", 0) == 0) {
        unmounted = runShellCommand(
            "udisksctl unmount -b " + shellQuote(devicePath) + " --no-user-interaction",
            &commandError);

        if (unmounted && !isNvme) {
            const std::string drivePath = parentDriveForDevice(devicePath);
            if (!drivePath.empty())
                runShellCommand("udisksctl power-off -b " + shellQuote(drivePath) + " --no-user-interaction", nullptr);
        }
    }

    if (!unmounted)
        unmounted = runShellCommand("umount " + shellQuote(mountPath), &commandError);

    if (unmounted && isNvme && !detachNvmeController(devicePath, &commandError))
        unmounted = false;

    if (unmounted && isNvme && !startNvmeReinsertWatcherAtPath(mountPath, &commandError))
        unmounted = false;

    if (unmounted)
        return true;

    const std::string lower = commandError;
    if (errorMessage) {
        if (lower.find("Authentication is required") != std::string::npos ||
            lower.find("not authorized") != std::string::npos ||
            lower.find("another user") != std::string::npos) {
            *errorMessage = isNvme
                ? "Media eject needs sudo permission to detach the NVMe controller."
                : "Media eject needs permission. Add a UDisks polkit rule for this user.";
        } else {
            *errorMessage = commandError.empty() ? "Media could not be ejected." : commandError;
        }
    }
    return false;
}

bool formatMediaAtPath(const std::string &mountPath,
                       const std::string &filesystemType,
                       std::string *errorMessage)
{
    const std::string normalizedFilesystemType = normalizedFormatFilesystemType(filesystemType);
    if (normalizedFilesystemType.empty() || normalizedFilesystemType == "ext4") {
        if (errorMessage)
            *errorMessage = "Select exFAT, FAT32, or NTFS before formatting.";
        return false;
    }

    runShellCommand("sync", nullptr);

    const std::string devicePath = mountedDeviceForPath(mountPath);
    if (devicePath.rfind("/dev/", 0) != 0) {
        if (errorMessage)
            *errorMessage = "Could not determine which card device to format.";
        return false;
    }

    const std::string volumeLabel = volumeLabelForDevicePath(devicePath);
    const std::string formatLabel = volumeLabelForFormat(volumeLabel, normalizedFilesystemType);

    bool unmounted = runShellCommand(
        "udisksctl unmount -b " + shellQuote(devicePath) + " --no-user-interaction",
        errorMessage);
    if (!unmounted)
        unmounted = runShellCommand("umount " + shellQuote(mountPath), errorMessage);

    if (!unmounted) {
        if (errorMessage && errorMessage->find("Authentication is required") != std::string::npos)
            *errorMessage = "Formatting needs permission to unmount the card first.";
        else if (errorMessage && errorMessage->empty())
            *errorMessage = "The card could not be unmounted for formatting.";
        return false;
    }

    const std::string toolName = formatFilesystemToolName(normalizedFilesystemType);
    const std::string toolPath = formatFilesystemToolPath(normalizedFilesystemType);
    if (toolPath.empty()) {
        if (errorMessage)
            *errorMessage = toolName + " is not installed on the Pi.";
        return false;
    }

    std::string formatCommand;
    if (normalizedFilesystemType == "exfat") {
        formatCommand = "sudo -n " + shellQuote(toolPath) + " -n " + shellQuote(formatLabel)
            + " " + shellQuote(devicePath);
    } else if (normalizedFilesystemType == "vfat") {
        formatCommand = "sudo -n " + shellQuote(toolPath) + " -F 32 -n " + shellQuote(formatLabel)
            + " " + shellQuote(devicePath);
    } else if (normalizedFilesystemType == "ntfs") {
        formatCommand = "sudo -n " + shellQuote(toolPath) + " -f -F -L " + shellQuote(formatLabel)
            + " " + shellQuote(devicePath);
    }

    std::string formatError;
    if (formatCommand.empty() || !runShellCommand(formatCommand, &formatError)) {
        if (errorMessage) {
            if (formatError.find("password") != std::string::npos ||
                formatError.find("permission denied") != std::string::npos ||
                formatError.find("not allowed") != std::string::npos) {
                *errorMessage = "Formatting the card needs sudo permission.";
            } else if ((formatError.find("not found") != std::string::npos ||
                        formatError.find("Could not start") != std::string::npos) &&
                       !toolName.empty()) {
                *errorMessage = toolName + " is not installed on the Pi.";
            } else {
                *errorMessage = formatError.empty()
                    ? ("The card could not be formatted as " + formatFilesystemDisplayName(normalizedFilesystemType) + ".")
                    : formatError;
            }
        }
        return false;
    }

    runShellCommand("sync", nullptr);
    runShellCommand("udevadm settle", nullptr);

    bool remounted = false;
    for (int attempt = 0; attempt < 10 && !remounted; ++attempt) {
        if (errorMessage)
            errorMessage->clear();
        remounted = mountFormattedDeviceAtPath(devicePath, mountPath, normalizedFilesystemType, errorMessage);
        if (!remounted) {
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
            runShellCommand("udevadm settle", nullptr);
        }
    }

    if (!remounted) {
        if (errorMessage &&
            (errorMessage->find("password") != std::string::npos ||
             errorMessage->find("permission denied") != std::string::npos ||
             errorMessage->find("not allowed") != std::string::npos)) {
            *errorMessage = "The card was formatted, but remounting it needs sudo permission.";
        } else if (errorMessage && errorMessage->empty()) {
            *errorMessage = "The card was formatted, but it could not be mounted again.";
        }
        return false;
    }

    return true;
}

std::string writeSpeedResultText(bool mediaMounted,
                                 bool running,
                                 const std::string &error,
                                 double lastWriteSpeedMBps)
{
    if (!mediaMounted)
        return "No Media";
    if (running)
        return "Testing...";
    if (!error.empty())
        return "Test Failed";
    if (lastWriteSpeedMBps > 0.0) {
        std::ostringstream out;
        out << std::fixed << std::setprecision(lastWriteSpeedMBps >= 100.0 ? 0 : 1)
            << lastWriteSpeedMBps << " MB/s";
        return out.str();
    }
    return "Not Tested";
}

std::string writeSpeedDetailText(bool mediaMounted,
                                 bool running,
                                 const std::string &error,
                                 uint64_t currentBytes,
                                 uint64_t lastBytes,
                                 bool currentUsedFio,
                                 bool lastUsedFio,
                                 double lastWriteSpeedMBps)
{
    if (!mediaMounted)
        return "Mount /media/RAW to run a media speed test.";

    const uint64_t bytes = running ? currentBytes : lastBytes;
    const uint64_t testMiB = bytes / (1024ull * 1024ull);

    if (running) {
        return currentUsedFio
            ? ("Running a " + std::to_string(testMiB) + " MB direct fio write test (QD32)...")
            : ("Running a " + std::to_string(testMiB) + " MB sequential write test...");
    }

    if (!error.empty())
        return error;

    if (lastWriteSpeedMBps > 0.0) {
        return lastUsedFio
            ? ("Measured with a " + std::to_string(testMiB) + " MB direct fio write test (QD32).")
            : ("Measured with a " + std::to_string(testMiB) + " MB sequential write test.");
    }

    return "Runs a temporary direct write test and removes the file afterwards.";
}

std::string formatBytesHuman(uint64_t bytes)
{
    static constexpr const char *kUnits[] = { "B", "KB", "MB", "GB", "TB" };
    double value = static_cast<double>(bytes);
    size_t unitIndex = 0;
    while (value >= 1024.0 && unitIndex < (sizeof(kUnits) / sizeof(kUnits[0])) - 1) {
        value /= 1024.0;
        ++unitIndex;
    }

    std::ostringstream out;
    const int precision = (value >= 100.0 || unitIndex == 0) ? 0 : 1;
    out << std::fixed << std::setprecision(precision) << value << ' ' << kUnits[unitIndex];
    return out.str();
}

std::string formatUptimeHuman(uint64_t uptimeSeconds)
{
    const uint64_t days = uptimeSeconds / 86400ull;
    const uint64_t hours = (uptimeSeconds % 86400ull) / 3600ull;
    const uint64_t minutes = (uptimeSeconds % 3600ull) / 60ull;

    std::ostringstream out;
    if (days > 0) {
        out << days << "d " << hours << "h " << minutes << "m";
        return out.str();
    }
    if (hours > 0) {
        out << hours << "h " << minutes << "m";
        return out.str();
    }
    out << minutes << "m";
    return out.str();
}

uint64_t readMemInfoValueKb(const std::string &key)
{
    std::ifstream input("/proc/meminfo");
    std::string name;
    uint64_t value = 0;
    std::string unit;
    while (input >> name >> value >> unit) {
        if (!name.empty() && name.back() == ':')
            name.pop_back();
        if (name == key)
            return value;
    }
    return 0;
}

void closeFdIfOpen(int *fd)
{
    if (!fd || *fd < 0)
        return;
    ::close(*fd);
    *fd = -1;
}

bool sendAllBytes(int fd, const void *data, size_t size)
{
    const auto *bytes = static_cast<const uint8_t *>(data);
    size_t remaining = size;
    while (remaining > 0) {
        const ssize_t written = ::send(fd, bytes, remaining, MSG_NOSIGNAL);
        if (written <= 0)
            return false;
        bytes += written;
        remaining -= static_cast<size_t>(written);
    }
    return true;
}

uint8_t clampByte(int value)
{
    return static_cast<uint8_t>(std::clamp(value, 0, 255));
}

std::pair<uint32_t, uint32_t> scaledWebPreviewSize(uint32_t sourceWidth, uint32_t sourceHeight)
{
    if (sourceWidth == 0 || sourceHeight == 0)
        return {0, 0};

    const double widthScale = static_cast<double>(kWebPreviewMaxWidth) / static_cast<double>(sourceWidth);
    const double heightScale = static_cast<double>(kWebPreviewMaxHeight) / static_cast<double>(sourceHeight);
    const double scale = std::min({1.0, widthScale, heightScale});

    uint32_t width = static_cast<uint32_t>(std::lround(static_cast<double>(sourceWidth) * scale));
    uint32_t height = static_cast<uint32_t>(std::lround(static_cast<double>(sourceHeight) * scale));
    width = std::max(2u, width & ~1u);
    height = std::max(2u, height & ~1u);
    return {width, height};
}

void downsampleNearestPlane(const uint8_t *source,
                            uint32_t sourceWidth,
                            uint32_t sourceHeight,
                            uint32_t sourceStride,
                            uint8_t *target,
                            uint32_t targetWidth,
                            uint32_t targetHeight,
                            uint32_t targetStride)
{
    if (!source || !target || sourceWidth == 0 || sourceHeight == 0
        || targetWidth == 0 || targetHeight == 0) {
        return;
    }

    const bool sameWidth = sourceWidth == targetWidth;
    const bool halfWidth = sourceWidth == targetWidth * 2u;
    const uint64_t xStep = halfWidth || sameWidth
        ? 0
        : (static_cast<uint64_t>(sourceWidth) << 32u) / targetWidth;

    for (uint32_t y = 0; y < targetHeight; ++y) {
        const uint32_t sourceY = std::min(
            sourceHeight - 1u,
            static_cast<uint32_t>((static_cast<uint64_t>(y) * sourceHeight) / targetHeight));
        const uint8_t *sourceRow = source + static_cast<size_t>(sourceY) * sourceStride;
        uint8_t *targetRow = target + static_cast<size_t>(y) * targetStride;

        if (sameWidth) {
            std::memcpy(targetRow, sourceRow, targetWidth);
            continue;
        }

        if (halfWidth) {
            uint32_t x = 0;
#if defined(__aarch64__) || defined(__ARM_NEON)
            for (; x + 16u <= targetWidth; x += 16u) {
                const uint8x16x2_t pixels = vld2q_u8(sourceRow + static_cast<size_t>(x) * 2u);
                vst1q_u8(targetRow + x, pixels.val[0]);
            }
#endif
            for (; x < targetWidth; ++x)
                targetRow[x] = sourceRow[x * 2u];
            continue;
        }

        uint64_t sourceX = 0;
        for (uint32_t x = 0; x < targetWidth; ++x) {
            targetRow[x] = sourceRow[std::min(sourceWidth - 1u,
                                              static_cast<uint32_t>(sourceX >> 32u))];
            sourceX += xStep;
        }
    }
}

bool convertPlanarYuv420ToRgb(const uint8_t *yPlane,
                              uint32_t yStride,
                              const uint8_t *uPlane,
                              uint32_t uStride,
                              const uint8_t *vPlane,
                              uint32_t vStride,
                              uint32_t width,
                              uint32_t height,
                              std::vector<uint8_t> *rgb)
{
    if (!yPlane || !uPlane || !vPlane || width == 0 || height == 0 || !rgb)
        return false;

    rgb->resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u);
    const uint32_t chromaWidth = std::max(1u, width / 2);
    const uint32_t chromaHeight = std::max(1u, height / 2);

    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t chromaY = std::min(chromaHeight - 1, y / 2);
        uint8_t *row = rgb->data() + (static_cast<size_t>(y) * static_cast<size_t>(width) * 3u);
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t chromaX = std::min(chromaWidth - 1, x / 2);
            const int yValue = static_cast<int>(yPlane[(static_cast<size_t>(y) * yStride) + x]);
            const int uValue = static_cast<int>(uPlane[(static_cast<size_t>(chromaY) * uStride) + chromaX]);
            const int vValue = static_cast<int>(vPlane[(static_cast<size_t>(chromaY) * vStride) + chromaX]);

            const int c = yValue - 16;
            const int d = uValue - 128;
            const int e = vValue - 128;
            row[(static_cast<size_t>(x) * 3u) + 0] = clampByte((298 * c + 409 * e + 128) >> 8);
            row[(static_cast<size_t>(x) * 3u) + 1] = clampByte((298 * c - 100 * d - 208 * e + 128) >> 8);
            row[(static_cast<size_t>(x) * 3u) + 2] = clampByte((298 * c + 516 * d + 128) >> 8);
        }
    }

    return true;
}

#if APERTARCORE_HAS_TURBOJPEG
struct TurboJpegCompressor {
    TurboJpegCompressor()
        : handle(tjInitCompress())
    {
    }

    ~TurboJpegCompressor()
    {
        if (handle)
            tjDestroy(handle);
    }

    tjhandle handle = nullptr;
};

bool encodeYuv420ToJpeg(const uint8_t *yuv,
                        uint32_t width,
                        uint32_t height,
                        const uint32_t planeOffsets[3],
                        const uint32_t planeStrides[3],
                        int quality,
                        std::vector<uint8_t> *outJpeg)
{
    if (!yuv || width == 0 || height == 0 || !planeOffsets || !planeStrides || !outJpeg)
        return false;

    thread_local TurboJpegCompressor compressor;
    if (!compressor.handle)
        return false;

    const unsigned long outputBound = tjBufSize(static_cast<int>(width),
                                                static_cast<int>(height),
                                                TJSAMP_420);
    if (outputBound == 0 || outputBound == std::numeric_limits<unsigned long>::max())
        return false;

    outJpeg->resize(static_cast<size_t>(outputBound));
    unsigned char *compressed = outJpeg->data();
    unsigned long compressedSize = outputBound;
    const unsigned char *planes[3] = {
        yuv + planeOffsets[0],
        yuv + planeOffsets[1],
        yuv + planeOffsets[2],
    };
    const int strides[3] = {
        static_cast<int>(planeStrides[0]),
        static_cast<int>(planeStrides[1]),
        static_cast<int>(planeStrides[2]),
    };
    const int rc = tjCompressFromYUVPlanes(compressor.handle,
                                           planes,
                                           static_cast<int>(width),
                                           strides,
                                           static_cast<int>(height),
                                           TJSAMP_420,
                                           &compressed,
                                           &compressedSize,
                                           quality,
                                           TJFLAG_FASTDCT | TJFLAG_NOREALLOC);
    const bool ok = (rc == 0 && compressed && compressedSize > 0);
    if (ok)
        outJpeg->resize(static_cast<size_t>(compressedSize));
    else
        outJpeg->clear();
    return ok;
}
#elif APERTARCORE_HAS_JPEG
bool encodeYuv420ToJpeg(const uint8_t *yuv,
                        uint32_t width,
                        uint32_t height,
                        const uint32_t planeOffsets[3],
                        const uint32_t planeStrides[3],
                        int quality,
                        std::vector<uint8_t> *outJpeg)
{
    if (!yuv || width == 0 || height == 0 || !planeOffsets || !planeStrides || !outJpeg)
        return false;

    std::vector<uint8_t> rgb;
    if (!convertPlanarYuv420ToRgb(yuv + planeOffsets[0],
                                  planeStrides[0],
                                  yuv + planeOffsets[1],
                                  planeStrides[1],
                                  yuv + planeOffsets[2],
                                  planeStrides[2],
                                  width,
                                  height,
                                  &rgb)) {
        return false;
    }

    jpeg_compress_struct cinfo{};
    jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    unsigned char *compressed = nullptr;
    unsigned long compressedSize = 0;
    jpeg_mem_dest(&cinfo, &compressed, &compressedSize);

    cinfo.image_width = width;
    cinfo.image_height = height;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    const size_t rowStride = static_cast<size_t>(width) * 3;
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = rgb.data() + (static_cast<size_t>(cinfo.next_scanline) * rowStride);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    outJpeg->assign(compressed, compressed + compressedSize);
    jpeg_destroy_compress(&cinfo);
    std::free(compressed);
    return true;
}
#endif

struct PowerSupplySnapshot
{
    std::optional<double> powerW;
    std::optional<double> voltageV;
    std::optional<double> currentA;
    std::optional<double> capacityPercent;
};

struct Ina219HardwareConfig
{
    bool enabled = true;
    int busNumber = 4;
    int address = 0x40;
};

std::filesystem::path defaultHardwareConfigPath()
{
    return "/home/pi/apertar-hardware.conf";
}

std::vector<std::filesystem::path> hardwareConfigCandidatePaths()
{
    std::vector<std::filesystem::path> candidates;
    if (const char *envPath = std::getenv("APERTAR_HARDWARE_CONFIG"); envPath && *envPath)
        candidates.emplace_back(envPath);

    candidates.push_back(defaultHardwareConfigPath());
    candidates.emplace_back("/boot/firmware/apertar-hardware.conf");
    candidates.emplace_back("/boot/apertar-hardware.conf");

    std::vector<std::filesystem::path> unique;
    for (const auto &path : candidates) {
        if (path.empty())
            continue;
        if (std::find(unique.begin(), unique.end(), path) == unique.end())
            unique.push_back(path);
    }
    return unique;
}

std::filesystem::path editableHardwareConfigPath()
{
    if (const char *envPath = std::getenv("APERTAR_HARDWARE_CONFIG"); envPath && *envPath)
        return std::filesystem::path(envPath);
    return defaultHardwareConfigPath();
}

std::string hardwareConfigDisplayPath(const std::filesystem::path &path)
{
    const std::string value = path.string();
    if (const char *home = std::getenv("HOME"); home && *home) {
        const std::string homeText(home);
        if (value == homeText)
            return "~";
        if (value.rfind(homeText + "/", 0) == 0)
            return "~/" + value.substr(homeText.size() + 1);
    }
    return value;
}

// What the validator needs to know about this Pi: the I2C buses and GPIO chips that exist and the DPI overlays in
// config.txt.
hwconf::Facts hardwareConfigFacts()
{
    hwconf::Facts facts;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/dev", error)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("i2c-", 0) == 0 && hwconf::allDigits(name.substr(4)))
            facts.buses.push_back(std::stoi(name.substr(4)));
    }
    std::sort(facts.buses.begin(), facts.buses.end());
    facts.known = !facts.buses.empty();
    facts.dpiLines = hwconf::parseConfigTxt(readTextFileRaw(bootConfigPath())).dpiLines;
    for (const hardware::GpioChipInfo &chip : hardware::listGpioChips())
        facts.gpioChips.push_back({chip.path, chip.label, chip.lines});
    facts.headerChip = hardware::headerGpioChipPath();
    return facts;
}

std::string controlsIssuesJson(const std::vector<hwconf::Issue> &issues)
{
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < issues.size(); ++i) {
        const hwconf::Issue &issue = issues[i];
        out << (i > 0 ? "," : "") << "{\"line\":" << issue.line
            << ",\"error\":" << (issue.error ? "true" : "false")
            << ",\"rule\":\"" << escapeJson(issue.rule) << "\""
            << ",\"section\":\"" << escapeJson(issue.section) << "\""
            << ",\"key\":\"" << escapeJson(issue.key) << "\""
            << ",\"message\":\"" << escapeJson(issue.message) << "\"}";
    }
    out << ']';
    return out.str();
}

std::string controlsReplacedJson(const hardware::ReplacedInfo &replaced)
{
    std::ostringstream out;
    out << "{\"replaced\":" << (replaced.replaced ? "true" : "false");
    if (replaced.replaced) {
        out << ",\"reason\":\"" << escapeJson(replaced.reason) << "\""
            << ",\"saved_at\":\"" << escapeJson(replaced.savedAt) << "\""
            << ",\"source\":\"" << escapeJson(replaced.source) << "\""
            << ",\"restore_revision\":\"" << escapeJson(replaced.restoreRevision) << "\"";
    }
    out << "}";
    return out.str();
}

size_t controlsErrorCount(const std::vector<hwconf::Issue> &issues)
{
    return static_cast<size_t>(std::count_if(issues.begin(), issues.end(), [](const hwconf::Issue &issue) { return issue.error; }));
}

std::string defaultHardwareConfigTemplate()
{
    return R"CONFIG(# Apertar hardware configuration
# Primary location: /home/pi/apertar-hardware.conf
# INA219 I2C bus example: /dev/i2c-4 -> bus=4
# Address can be decimal or hex.

[network]
# Hotspot fallback wait in seconds (0-86400); 0 removes the delay.
# An established Wi-Fi connection is left alone. Restart apertar-network.service after changes.
hotspot_delay_seconds=60

[ina219]
enabled=true
bus=4
address=0x40

[cfexpress_hat]
enabled=true
bus=10
address=0x34

[storage]
mount_path=/media/RAW
pcie_controller=1000110000.pcie
# Write buffer: frames = the original queue (12 frames; a frame is dropped when it is full), ram = a large RAM queue
# sized from the free memory at the start of a take (CineMate style). ram refuses itself when it would be smaller
# than the original queue. Takes effect at the next take.
# buffer=frames
# buffer_ram_fraction=0.6
# buffer_ram_floor_mb=512
# buffer_ram_max_fraction=0.5
# Safety stop: ram mode ends the take cleanly (every queued frame is still written) when the buffer is this full, in percent. 0 = never; 50 to 99.
# buffer_stop_percent=90
# Split a take into part_NNN folders inside the clip (an exFAT create walks the whole folder, so long takes in one folder
# get slower): on splits every cDNG and lossy DNG take (the default), auto only where a flat folder would not last 30 minutes
# (exFAT or FAT above 32 fps), off keeps every frame in the clip folder. MLV is never split.
# Takes effect at the next take. Resolve and Premiere import one folder as one clip: split clips are merged first.
# split=on
# Frames per part, 100 to 100000.
# frames_per_folder=5000
# Merge split clips back into one folder while the camera is idle (on, the default) or leave them split (off).
# clip_merge=on

[media]
# Storage pre-roll: a short test take at the sensor's maximum fps through the real write path, deleted at once (CineMate's warm-up).
# preroll=on runs it when Core starts, when a card is inserted and after a format (default off); the command storage_preroll always works. Read at each request.
# preroll=off
# Length in seconds, 1 to 10.
# preroll_seconds=2

[camera]
# Highest ISO in Clear HDR, per sensor mode; 0 = no cap. SDR is never capped. Restart Core after a change.
# 12-bit: the sensor merges HG/LG only up to gain code 57 (17.1 dB) = ISO 720.
# 16-bit: the driver caps Clear HDR gain at code 80 (24 dB) = ISO 1585.
# clear_hdr_iso_max_12bit=720
# clear_hdr_iso_max_16bit=1585

[lens]
# Pinefeat CEF168 lens controller (Canon EF), when its cef168 driver is loaded. The saved lenses (aperture range,
# calibration, last iris) are in ~/.config/apertar-core/lenses.conf, written by the WebUI's Lens pane; these two steps
# are global, and the WebUI writes them too.
# One focus step (a knob detent, lens_focus_up/down), in percent of the lens's focus range: 0.1 to 100.
# focus_step_percent=1
# One iris step (lens_iris_up/down), in third stops: 1 to 9.
# iris_step_thirds=1
# The board's serial port, read only: the lens's focal length and aperture range (the iris limits follow it, the recording
# writes the focal length). Empty = off. On a Pi 5 / CM5 the GPIO14/15 UART0 needs dtoverlay=uart0-pi5 in
# /boot/firmware/config.txt and then is /dev/ttyAMA0; never /dev/serial0 (the debug console). 115200 8N1.
# PicoBlade cable: 1 GND, 2 board RXD <- Pi TX (GPIO14), 3 board TXD -> Pi RX (GPIO15), 4 VCC left unconnected.
# serial_device=/dev/ttyAMA0
# The touch UI shows the focus distance on the camera screen: true or false.
# ui_focus_distance=false
# The focus distance as one value, the middle of the lens's distance zone (0.25 m for 0.23-0.26 m, infinity for a zone that
# reaches it), on the camera screen, the HDMI, the WebUI and the M5 remote: true or false.
# ui_focus_distance_mean=false
# With the imx477 driver 0.0.3 installed, Core adds ,cef168 to the imx477 line in /boot/firmware/config.txt at start
# (the lens driver loads from the next reboot): true or false.
# auto_overlay=true

[display]
# Resolutions: 720x720(Default), 640x480, 800x480, 1280x720, 1024x600, 1920x1080
# Layouts:
# square (For 720x720)
# landscape_compact (For 640x480 and 800x480)
# landscape_medium (For 1024x600)
# landscape (For 1280x720)
# landscape_large (For 1920x1080)
ui_width=720
ui_height=720
ui_layout=square
controls_opacity=1.0
# Zoom button magnification: 1.0-4.0; restart the UI after changing this.
zoom_toggle_factor=4.0
controls_mode=Light
rotation=0
windowed=false
hdmi_external_only=false

[run_script]
# run_script (alias script) runs all configured scripts sequentially, up to five.
# run_script1..run_script5 (aliases script1..script5) select individual slots.
# Group slots: P2=run_script1,run_script3. Runs as pi, without automatic sudo.
# Absolute paths; path is script 1 (path1 is an alias). Leave unused slots empty.
# Duplicate pending/running slots are ignored. Shutdown cancels remaining jobs.
path=
path2=
path3=
path4=
path5=

[imu]
# Current options: driver=mpu6050, bmi160, bmi270, icm42688p.
# Free-running IMUs use sync_offset_ms to bake in a measured Gyroflow sync correction.
enabled=true
driver=mpu6050
sync_mode=free_run
sync_offset_ms=0

[mpu6050]
# Optional gyro/accelerometer sidecar recording for Gyroflow stabilization.
# Enable "Record Gyro Data" in Record settings to write a .gcsv beside each clip.
enabled=true
bus=1
address=0x68
sample_rate_hz=500
gyro_range_dps=1000
accel_range_g=8
dlpf_hz=98
use_fifo=true
fifo_batch_samples=24
# orientation uses Gyroflow axis notation. For chip facing back, X left, Y down, use xYz.
orientation=XYZ
# UI-only neutral level reference. Use Set Level in Gyro Calibration to update these.
level_reference_set=false
level_reference_orientation=XYZ
level_accel_x=0
level_accel_y=0
level_accel_z=0
# Prefer stored/manual bias. Set auto_calibrate_seconds only if the camera is guaranteed still after pressing record.
auto_calibrate_seconds=0
gyro_bias_x=0
gyro_bias_y=0
gyro_bias_z=0
# Optional Gyroflow rolling-shutter metadata. Direction: 0=top-bottom, 1=bottom-top.
frame_readout_time_ms=0
frame_readout_direction=0

[bmi160]
# Direct-polled Bosch BMI160 IMU. Use driver=bmi160 in [imu] to select it.
enabled=false
bus=1
address=0x68
sample_rate_hz=500
gyro_range_dps=1000
accel_range_g=8
use_fifo=false
orientation=XYZ
level_reference_set=false
level_reference_orientation=XYZ
level_accel_x=0
level_accel_y=0
level_accel_z=0
auto_calibrate_seconds=0
gyro_bias_x=0
gyro_bias_y=0
gyro_bias_z=0
frame_readout_time_ms=0
frame_readout_direction=0

[bmi270]
# Direct-polled Bosch BMI270 IMU. Some boards need their Bosch config blob initialized by their driver.
enabled=false
bus=1
address=0x68
sample_rate_hz=500
gyro_range_dps=1000
accel_range_g=8
use_fifo=false
orientation=XYZ
level_reference_set=false
level_reference_orientation=XYZ
level_accel_x=0
level_accel_y=0
level_accel_z=0
auto_calibrate_seconds=0
gyro_bias_x=0
gyro_bias_y=0
gyro_bias_z=0
frame_readout_time_ms=0
frame_readout_direction=0

[icm42688p]
# Direct-polled TDK InvenSense ICM42688-P IMU. Use driver=icm42688p in [imu] to select it.
enabled=false
bus=1
address=0x68
sample_rate_hz=500
gyro_range_dps=1000
accel_range_g=8
use_fifo=false
orientation=XYZ
level_reference_set=false
level_reference_orientation=XYZ
level_accel_x=0
level_accel_y=0
level_accel_z=0
auto_calibrate_seconds=0
gyro_bias_x=0
gyro_bias_y=0
gyro_bias_z=0
frame_readout_time_ms=0
frame_readout_direction=0

[pcf8574]
# Pin actions include capture, record_toggle, iso_up/down, fps_up/down, wb_up/down,
# exact shortcuts like iso200, wb5000, fps24, resolution4056x2280,
# EV actions: ev0, ev1, ev-1, ev_up, ev_down (1/3 EV steps, -3..+3).
# These adjust auto exposure without enabling Auto ISO/shutter.
# and recindicatorled for one recording LED output pin.
# standby (alias standby_toggle) sleeps on press; a button press wakes only.
# Example: P2=standby or encoder0_press=standby. Put standby last in a group.
enabled=false
bus=1
address=0x20
active_low=true
poll_ms=40
debounce_ms=60
# A pin that reads pressed when Core starts is ignored until released; true takes it as a normally closed (1-0-1) button.
# invert_on_start=false

[neorotary4]
# Optional Adafruit NeoRotary 4 / seesaw quad rotary encoder. Each knob has clockwise, counter-clockwise and press actions.
# Actions use the same names as [pcf8574]. Set an action to none to disable it.
# Turn while the push is held: encoderN_held_cw / encoderN_held_ccw, e.g. encoder1_held_cw=lens_iris_up and
# encoder1_held_ccw=lens_iris_down. A knob with them runs its press on release, when it did not turn while held.
enabled=false
bus=1
address=0x49
poll_ms=30
debounce_ms=60
invert_direction=false
reset_on_start=false
max_events_per_poll=8
encoder0_cw=iso_up
encoder0_ccw=iso_down
encoder0_press=iso
encoder1_cw=shutter_up
encoder1_ccw=shutter_down
encoder1_press=shutter
encoder2_cw=wb_up
encoder2_ccw=wb_down
encoder2_press=wb
encoder3_cw=fps_up
encoder3_ccw=fps_down
encoder3_press=resolution

[gpio_buttons]
# GPIO button actions use the same names as [pcf8574].
# Grove digital ports use the BCM number printed on the Grove Base HAT, for example D5 -> d5.
# Example: d17=recindicatorled reserves GPIO17 as the recording LED output.
enabled=false
# chip=auto is the Pi's 40-pin header; another chip by path, for example /dev/gpiochip13.
chip=auto
active_low=true
pull=up
poll_ms=12
debounce_ms=60
# A button that reads pressed when Core starts is ignored until released; true takes it as a normally closed (1-0-1) button.
# invert_on_start=false
# Example buttons (GPIO 5 and 6 are also the pins of the [gpio_encoders] example):
# d5=capture
# d6=eject

[gpio_encoders]
# Optional direct GPIO / Grove incremental rotary encoders. Press, cw and ccw actions use the names of [pcf8574].
# For Grove Encoder, connect SIGA/SIGB to the two configured digital pins.
# chip, active_low, pull, poll_ms and debounce_ms are shared with [gpio_buttons]: set them there.
enabled=false
# Example encoder:
# encoder0_a=5
# encoder0_b=6
# encoder0_cw=iso_up
# encoder0_ccw=iso_down
# encoder0_press_gpio=13
# encoder0_press=iso
# encoder0_held_cw=lens_iris_up       (turn while the push is held; needs encoder0_press_gpio)
# encoder0_held_ccw=lens_iris_down
# encoder0_steps_per_event=4

[gpio_switches]
# Optional two- and three-way switches on GPIO pins; chip, pull, active_low and debounce_ms come from [gpio_buttons].
# Two-way: switch0_pins=17, switch0_on=..., switch0_off=...
# Three-way: switch1_pins=22,23, switch1_position0=... (22 closed), switch1_position1=... (middle), switch1_position2=... (23 closed)
# The position a switch is in is applied when Core starts.
enabled=false

[grove_analog]
# Optional Grove Base HAT analog controls: potentiometers, sliders, rotary angle sensors.
# ADC address is usually 0x04 on STM32 HATs and 0x08 on newer MM32 HATs.
enabled=false
bus=1
address=0x04
poll_ms=80
deadband=32
emit_on_start=false
a0=wb
a0_min=2500
a0_max=8000
a0_step=50
a1=iso
a1_mode=preset

[trigger_output]
# Optional capture trigger pulse for DIY hot shoe, flash sync, tally, or accessories.
# target=gpio uses a Raspberry Pi GPIO line. target=pcf8574 uses a PCF8574 pin.
# For hot-shoe style trigger circuits use an optocoupler/transistor; do not connect flash trigger voltage directly to a Pi GPIO.
enabled=false
target=gpio
events=recording_start,still,timelapse_frame
pulse_ms=80
active_high=false
gpiochip=auto
line=17
open_drain=true
# For target=pcf8574, bus/address default to the [pcf8574] section unless overridden here.
# bus=1
# address=0x20
pcf_pin=0

[recording_indicator]
# Optional recording tally LED. You can also set pinX=recindicatorled in [pcf8574]
# or dX=recindicatorled in [gpio]/[gpio_buttons].
# Default active_low wiring: 3.3V -> resistor -> LED -> output pin.
enabled=false
target=gpio
gpiochip=auto
line=17
active_high=false
open_drain=false
# For target=pcf8574, bus/address default to [pcf8574] unless overridden here.
# bus=10
# address=0x20
pcf_pin=7

)CONFIG";
}

std::optional<int> parseConfigInteger(const std::string &text)
{
    const std::string trimmed = trimAscii(text);
    if (trimmed.empty())
        return std::nullopt;

    char *end = nullptr;
    errno = 0;
    const long value = std::strtol(trimmed.c_str(), &end, 0);
    if (errno != 0 || end == trimmed.c_str())
        return std::nullopt;

    while (*end != '\0') {
        if (!std::isspace(static_cast<unsigned char>(*end)))
            return std::nullopt;
        ++end;
    }

    return static_cast<int>(value);
}

bool parseConfigBool(const std::string &text, bool fallback)
{
    std::string value = text;
    const std::size_t hash = value.find('#');
    const std::size_t semi = value.find(';');
    std::size_t comment = std::string::npos;
    if (hash != std::string::npos)
        comment = hash;
    if (semi != std::string::npos)
        comment = comment == std::string::npos ? semi : std::min(comment, semi);
    if (comment != std::string::npos)
        value.resize(comment);

    const std::string normalized = lowerAscii(trimAscii(value));
    if (normalized == "1" || normalized == "true" || normalized == "yes" ||
        normalized == "on" || normalized == "enabled")
        return true;
    if (normalized == "0" || normalized == "false" || normalized == "no" ||
        normalized == "off" || normalized == "disabled")
        return false;
    return fallback;
}

Ina219HardwareConfig loadIna219HardwareConfig()
{
    Ina219HardwareConfig config;
    std::error_code ec;

    for (const auto &path : hardwareConfigCandidatePaths()) {
        if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec))
            continue;

        std::ifstream input(path);
        if (!input.is_open())
            continue;

        bool inIna219Section = false;
        std::string line;
        while (std::getline(input, line)) {
            std::string trimmed = trimAscii(line);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
                continue;

            if (trimmed.front() == '[' && trimmed.back() == ']') {
                inIna219Section = lowerAscii(trimmed) == "[ina219]";
                continue;
            }

            if (!inIna219Section)
                continue;

            const std::size_t eq = trimmed.find('=');
            if (eq == std::string::npos)
                continue;

            const std::string key = lowerAscii(trimAscii(trimmed.substr(0, eq)));
            const std::string value = trimmed.substr(eq + 1);
            if (key == "enabled") {
                config.enabled = parseConfigBool(value, config.enabled);
                continue;
            }

            const auto parsed = parseConfigInteger(value);
            if (!parsed.has_value())
                continue;

            if (key == "bus" || key == "channel" || key == "i2c_bus") {
                if (*parsed >= 0 && *parsed <= 255)
                    config.busNumber = *parsed;
            } else if (key == "address" || key == "addr") {
                if (*parsed >= 0x03 && *parsed <= 0x77)
                    config.address = *parsed;
            }
        }

        return config;
    }

    return config;
}

// [cfexpress_hat] enabled/bus/address, as the automounter and the eject-time
// reinsert watcher read it. Off when no hardware config has the section.
CfeHatConfig loadCfeHatConfig()
{
    CfeHatConfig config;
    std::error_code ec;
    for (const auto &path : hardwareConfigCandidatePaths()) {
        if (!std::filesystem::exists(path, ec) || !std::filesystem::is_regular_file(path, ec))
            continue;
        std::ifstream input(path);
        if (!input.is_open())
            continue;
        bool inSection = false;
        std::string line;
        while (std::getline(input, line)) {
            std::string trimmed = trimAscii(line);
            if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
                continue;
            if (trimmed.front() == '[' && trimmed.back() == ']') {
                inSection = lowerAscii(trimmed) == "[cfexpress_hat]";
                if (inSection)
                    config.enabled = true;
                continue;
            }
            if (!inSection)
                continue;
            const std::size_t eq = trimmed.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = lowerAscii(trimAscii(trimmed.substr(0, eq)));
            const std::string value = trimmed.substr(eq + 1);
            if (key == "enabled") {
                config.enabled = parseConfigBool(value, config.enabled);
                continue;
            }
            const auto parsed = parseConfigInteger(value);
            if (!parsed.has_value())
                continue;
            if (key == "bus" || key == "channel" || key == "i2c_bus") {
                if (*parsed >= 0 && *parsed <= 255)
                    config.bus = *parsed;
            } else if (key == "address" || key == "addr") {
                if (*parsed >= 0x03 && *parsed <= 0x77)
                    config.address = *parsed;
            }
        }
        return config;
    }
    return config;
}

constexpr uint8_t kIna219RegConfig = 0x00;
constexpr uint8_t kIna219RegShuntVoltage = 0x01;
constexpr uint8_t kIna219RegBusVoltage = 0x02;
constexpr uint8_t kIna219RegPower = 0x03;
constexpr uint8_t kIna219RegCurrent = 0x04;
constexpr uint8_t kIna219RegCalibration = 0x05;

constexpr uint16_t kIna219Config32V3A = 0x399F;
constexpr uint16_t kIna219Calibration32V3A = 4096;

constexpr double kIna219CurrentLsbAmps = 0.0001;
constexpr double kIna219PowerLsbWatts = 0.002;
constexpr double kIna219ShuntMillivoltsPerBit = 0.01;
constexpr double kIna219ShuntOhms = 0.1;
constexpr double kIna219VoltageCalibrationOffset = 0.08;
constexpr double kIna219EstimatedPackSagOhms = 0.26;

bool writeIna219Register(int fd, uint8_t reg, uint16_t value)
{
    const char buffer[3] = {
        static_cast<char>(reg),
        static_cast<char>((value >> 8) & 0xff),
        static_cast<char>(value & 0xff)
    };

    return ::write(fd, buffer, sizeof(buffer)) == sizeof(buffer);
}

bool readIna219Register(int fd, uint8_t reg, uint16_t *value)
{
    if (!value)
        return false;

    const char regByte = static_cast<char>(reg);
    if (::write(fd, &regByte, 1) != 1)
        return false;

    unsigned char data[2] = { 0, 0 };
    if (::read(fd, data, sizeof(data)) != static_cast<ssize_t>(sizeof(data)))
        return false;

    *value = (static_cast<uint16_t>(data[0]) << 8) | static_cast<uint16_t>(data[1]);
    return true;
}

double estimateIna219BatteryPercent(double voltageV, double currentA)
{
    struct Sample {
        double voltage;
        int percent;
    };

    const double compensatedVoltage = std::clamp(
        voltageV + (std::max(0.0, currentA) * kIna219EstimatedPackSagOhms),
        13.2,
        16.8);

    static const std::array<Sample, 14> curve{{
        {13.2, 0},
        {14.0, 5},
        {14.3, 10},
        {14.6, 20},
        {14.8, 32},
        {15.0, 42},
        {15.2, 52},
        {15.4, 60},
        {15.6, 68},
        {15.8, 76},
        {16.0, 84},
        {16.2, 91},
        {16.4, 95},
        {16.8, 100}
    }};

    if (compensatedVoltage <= curve.front().voltage)
        return curve.front().percent;
    if (compensatedVoltage >= curve.back().voltage)
        return curve.back().percent;

    for (std::size_t i = 1; i < curve.size(); ++i) {
        if (compensatedVoltage <= curve[i].voltage) {
            const double x0 = curve[i - 1].voltage;
            const double x1 = curve[i].voltage;
            const double t = (compensatedVoltage - x0) / (x1 - x0);
            const double interpolated = curve[i - 1].percent + t * (curve[i].percent - curve[i - 1].percent);
            return std::clamp(std::round(interpolated), 0.0, 100.0);
        }
    }

    return 0.0;
}

PowerSupplySnapshot readIna219Snapshot()
{
    static const Ina219HardwareConfig config = loadIna219HardwareConfig();

    PowerSupplySnapshot snapshot;
    if (!config.enabled)
        return snapshot;

    const std::filesystem::path devicePath = std::filesystem::path("/dev") / ("i2c-" + std::to_string(config.busNumber));
    const int fd = ::open(devicePath.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return snapshot;

    auto closeFd = [&fd]() {
        ::close(fd);
    };

    if (::ioctl(fd, I2C_SLAVE, config.address) < 0) {
        closeFd();
        return snapshot;
    }

    if (!writeIna219Register(fd, kIna219RegConfig, kIna219Config32V3A) ||
        !writeIna219Register(fd, kIna219RegCalibration, kIna219Calibration32V3A)) {
        closeFd();
        return snapshot;
    }

    uint16_t busRaw = 0;
    uint16_t shuntRaw = 0;
    uint16_t currentRaw = 0;
    uint16_t powerRaw = 0;
    if (!readIna219Register(fd, kIna219RegBusVoltage, &busRaw) ||
        !readIna219Register(fd, kIna219RegShuntVoltage, &shuntRaw) ||
        !readIna219Register(fd, kIna219RegCurrent, &currentRaw) ||
        !readIna219Register(fd, kIna219RegPower, &powerRaw)) {
        closeFd();
        return snapshot;
    }

    closeFd();

    const double busVoltage = ((busRaw >> 3) * 4.0) / 1000.0;
    const auto signedShunt = static_cast<int16_t>(shuntRaw);
    const auto signedCurrent = static_cast<int16_t>(currentRaw);
    const double shuntMillivolts = signedShunt * kIna219ShuntMillivoltsPerBit;
    const double sourceVoltage = busVoltage + (shuntMillivolts / 1000.0);
    const double calibratedSourceVoltage = sourceVoltage + kIna219VoltageCalibrationOffset;

    double currentAmps = signedCurrent * kIna219CurrentLsbAmps;
    if (std::abs(currentAmps) < 1e-9 && std::abs(shuntMillivolts) > 1e-9)
        currentAmps = (shuntMillivolts / 1000.0) / kIna219ShuntOhms;

    double powerWatts = powerRaw * kIna219PowerLsbWatts;
    if (powerWatts <= 0.0 && calibratedSourceVoltage > 0.0 && currentAmps > 0.0)
        powerWatts = calibratedSourceVoltage * currentAmps;

    snapshot.voltageV = calibratedSourceVoltage;
    snapshot.currentA = currentAmps;
    snapshot.powerW = powerWatts;
    snapshot.capacityPercent = estimateIna219BatteryPercent(calibratedSourceVoltage, currentAmps);
    return snapshot;
}

PowerSupplySnapshot readPowerSupplySnapshot()
{
    PowerSupplySnapshot snapshot = readIna219Snapshot();
    if (snapshot.voltageV.has_value() || snapshot.powerW.has_value() ||
        snapshot.currentA.has_value() || snapshot.capacityPercent.has_value()) {
        return snapshot;
    }

    const std::filesystem::path base("/sys/class/power_supply");
    std::error_code ec;
    if (!std::filesystem::exists(base, ec))
        return snapshot;

    for (const auto &entry : std::filesystem::directory_iterator(base, ec)) {
        if (ec || !entry.is_directory())
            continue;

        const std::filesystem::path dir = entry.path();
        if (!snapshot.capacityPercent) {
            if (const auto capacity = readLongLongFile(dir / "capacity"))
                snapshot.capacityPercent = std::clamp(static_cast<double>(*capacity), 0.0, 100.0);
        }

        if (!snapshot.voltageV) {
            if (const auto voltageNow = readLongLongFile(dir / "voltage_now"))
                snapshot.voltageV = static_cast<double>(*voltageNow) / 1'000'000.0;
        }

        if (!snapshot.powerW) {
            if (const auto powerNow = readLongLongFile(dir / "power_now")) {
                snapshot.powerW = std::abs(static_cast<double>(*powerNow) / 1'000'000.0);
            } else {
                const auto currentNow = readLongLongFile(dir / "current_now");
                const auto voltageNow = readLongLongFile(dir / "voltage_now");
                if (!snapshot.currentA && currentNow)
                    snapshot.currentA = std::abs(static_cast<double>(*currentNow) / 1'000'000.0);
                if (currentNow && voltageNow) {
                    snapshot.powerW = std::abs((static_cast<double>(*currentNow) / 1'000'000.0) *
                                               (static_cast<double>(*voltageNow) / 1'000'000.0));
                }
            }
        }

        if (!snapshot.currentA) {
            if (const auto currentNow = readLongLongFile(dir / "current_now"))
                snapshot.currentA = std::abs(static_cast<double>(*currentNow) / 1'000'000.0);
        }
    }

    return snapshot;
}

std::optional<double> readCpuTemperatureC()
{
    const auto milliDegrees = readLongLongFile("/sys/class/thermal/thermal_zone0/temp");
    if (!milliDegrees)
        return std::nullopt;
    return static_cast<double>(*milliDegrees) / 1000.0;
}

// The NVMe controller of a media partition: /dev/nvme0n1p2 -> nvme0; "" when the device is not NVMe.
std::string nvmeControllerOfDevice(const std::string &devicePath)
{
    const std::string prefix = "/dev/nvme";
    if (devicePath.rfind(prefix, 0) != 0)
        return {};
    size_t end = prefix.size();
    while (end < devicePath.size() && std::isdigit(static_cast<unsigned char>(devicePath[end])))
        ++end;
    if (end == prefix.size() || end >= devicePath.size() || devicePath[end] != 'n')
        return {};
    return devicePath.substr(5, end - 5);
}

// Sectors (512 bytes) written to a block device since boot: field 7 of /sys/class/block/<name>/stat.
std::optional<uint64_t> readBlockSectorsWritten(const std::string &devicePath)
{
    const std::string name = std::filesystem::path(devicePath).filename().string();
    if (name.empty())
        return std::nullopt;
    std::ifstream input("/sys/class/block/" + name + "/stat");
    uint64_t field = 0;
    for (int index = 0; index < 7; ++index) {
        if (!(input >> field))
            return std::nullopt;
    }
    return field;
}

// The controller's hwmon directory (/sys/class/nvme/nvme0/hwmon1), "" when the kernel has none.
std::filesystem::path nvmeHwmonDirectory(const std::string &controller)
{
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator("/sys/class/nvme/" + controller, ec)) {
        if (ec)
            break;
        if (entry.path().filename().string().rfind("hwmon", 0) == 0)
            return entry.path();
    }
    return {};
}

std::optional<double> readMilliDegreesC(const std::filesystem::path &path)
{
    const auto milliDegrees = readLongLongFile(path);
    if (!milliDegrees)
        return std::nullopt;
    return static_cast<double>(*milliDegrees) / 1000.0;
}

std::optional<std::pair<uint64_t, uint64_t>> readCpuTicks()
{
    std::ifstream input("/proc/stat");
    std::string label;
    uint64_t user = 0;
    uint64_t nice = 0;
    uint64_t system = 0;
    uint64_t idle = 0;
    uint64_t iowait = 0;
    uint64_t irq = 0;
    uint64_t softirq = 0;
    uint64_t steal = 0;
    if (!(input >> label >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal))
        return std::nullopt;
    const uint64_t idleTicks = idle + iowait;
    const uint64_t totalTicks = user + nice + system + idle + iowait + irq + softirq + steal;
    return std::make_pair(idleTicks, totalTicks);
}

// Bytes per second a take writes, per format: the touch UI's per-frame model
// (Apertar-UI qml/CameraPage.qml estimatedFrameSizeMB), so the WebUI and the HDMI
// display agree. The raw frame follows rawBitDepth, 16 included (Clear HDR);
// the old model assumed 12-bit packed for every raw format (T21).
uint64_t estimatedRawBytesPerSecond(const CaptureSettings &settings)
{
    constexpr double MiB = 1024.0 * 1024.0;
    const double width = static_cast<double>(settings.resolution.width);
    const double height = static_cast<double>(settings.resolution.height);
    const double fps = std::max(1.0, settings.fps);
    if (settings.recordingFormat == RecordingFormat::Prores) {
        const double nominal = settings.proresProfile == ProresProfile::Proxy ? 45e6
            : settings.proresProfile == ProresProfile::LT ? 102e6
            : settings.proresProfile == ProresProfile::HQ ? 220e6 : 147e6;
        return static_cast<uint64_t>(nominal / 8.0 * width * height
            / (1920.0 * 1080.0) * settings.fps / 30.0 * 1.05);
    }
    if (settings.recordingFormat == RecordingFormat::H264) {
        const double outWidth = settings.h264Resolution.width ? settings.h264Resolution.width : width;
        const double outHeight = settings.h264Resolution.height ? settings.h264Resolution.height : height;
        const double pixels = outWidth * outHeight;
        const double mbps = (pixels >= 8000000 ? 70.0 : pixels >= 3500000 ? 42.0 : pixels >= 2000000 ? 24.0 : 14.0)
            * std::max(0.5, settings.fps / 30.0);
        return static_cast<uint64_t>(mbps * 1e6 / 8.0);
    }

    unsigned bits = settings.rawBitDepth ? settings.rawBitDepth : 12;
    if (settings.cdngLogApplied) {  // Log stores fewer bits per sample, but only where it is really applied
        if (const unsigned logBits = cdngLogBits(settings))
            bits = logBits;
    }
    const double rawMiB = width * height * bits / 8.0 / MiB;
    double frameMiB = 0;
    if (settings.recordingFormat == RecordingFormat::Mlv)
        frameMiB = std::max(1.0, rawMiB * 1.04 + 0.02);
    else if (settings.recordingFormat == RecordingFormat::LossyDng)
        frameMiB = settings.lossyDngRatio == LossyDngRatio::R5
            ? std::max(0.25, rawMiB / 5.0 + 0.10) : std::max(0.35, rawMiB / 3.0 + 0.12);
    else if (settings.cdngCompression == CdngCompression::LosslessJpeg)
        frameMiB = std::max(1.0, rawMiB * (bits <= 8 ? 0.82 : bits <= 10 ? 0.78 : 0.72) + 0.15);
    else
        frameMiB = std::max(1.0, rawMiB * 1.06 + 0.03);
    return static_cast<uint64_t>(frameMiB * MiB * fps);
}

// cam1's data rate (design 6.4), by the same model as cam0's, from cam1.settings: its size, fps, format, depth,
// compression and ProRes profile; what cam1.settings does not say stays cam0's. 0 while cam1 has reported nothing.
uint64_t cam1EstimatedBytesPerSecond(const std::string &json, CaptureSettings s)
{
    const auto width = jsonkeys::numberOf(json, "width");     // the first width/height is `resolution`'s
    const auto height = jsonkeys::numberOf(json, "height");
    if (!width || !height || *width <= 0 || *height <= 0)
        return 0;
    const auto text = [&](const char *key) { return jsonkeys::stringOf(json, key).value_or(""); };
    s.resolution.width = static_cast<unsigned>(*width);
    s.resolution.height = static_cast<unsigned>(*height);
    if (const auto fps = jsonkeys::numberOf(json, "fps"); fps && *fps > 0)
        s.fps = *fps;
    if (const std::string format = text("recording_format"); !format.empty())
        s.recordingFormat = recordingFormatFromNormalizedValue(format);
    if (const auto bits = jsonkeys::numberOf(json, "raw_bit_depth"); bits && *bits > 0)
        s.rawBitDepth = static_cast<unsigned>(*bits);
    s.cdngCompression = text("cdng_compression") == "lossless_jpeg" ? CdngCompression::LosslessJpeg : CdngCompression::Uncompressed;
    if (const std::string ratio = text("lossy_dng_ratio"); !ratio.empty())
        s.lossyDngRatio = lossyDngRatioFromString(ratio);
    if (const std::string profile = text("prores_profile"); !profile.empty())
        s.proresProfile = profile == "hq" ? ProresProfile::HQ : profile == "lt" ? ProresProfile::LT
                        : profile == "proxy" ? ProresProfile::Proxy : ProresProfile::Standard;
    if (const auto w = jsonkeys::numberOf(json, "h264_width"), h = jsonkeys::numberOf(json, "h264_height"); w && h) {
        s.h264Resolution.width = static_cast<unsigned>(*w);
        s.h264Resolution.height = static_cast<unsigned>(*h);
    }
    // Log stores fewer bits where cam1 says it is applied.
    s.cdngLogApplied = false;
    if (jsonkeys::boolOf(json, "cdng_log_applied").value_or(false))
        if (const auto logBits = jsonkeys::numberOf(json, "cdng_log_bits"); logBits && *logBits > 0)
            s.rawBitDepth = static_cast<unsigned>(*logBits);
    return estimatedRawBytesPerSecond(s);
}

// What the time-left figure assumes, for the WebUI's sub-label.
std::string timeLeftEstimateLabel(const CaptureSettings &settings, std::optional<double> cardMinutes)
{
    std::string format;
    const std::string bits = std::to_string(settings.rawBitDepth ? settings.rawBitDepth : 12) + "-bit";
    switch (settings.recordingFormat) {
    case RecordingFormat::Prores:
        format = std::string("ProRes ") + (settings.proresProfile == ProresProfile::Proxy ? "Proxy"
            : settings.proresProfile == ProresProfile::LT ? "LT" : settings.proresProfile == ProresProfile::HQ ? "HQ" : "422");
        break;
    case RecordingFormat::H264:
        format = "H.264";
        break;
    case RecordingFormat::Mlv:
        format = "MLV " + bits;
        break;
    case RecordingFormat::LossyDng:
        format = std::string("Lossy DNG ") + (settings.lossyDngRatio == LossyDngRatio::R5 ? "5:1 " : "3:1 ") + bits;
        break;
    default:
        format = "cDNG " + bits + (settings.cdngCompression == CdngCompression::LosslessJpeg ? " lossless" : "");
        break;
    }
    // The bar is time left out of the whole card's recording time in this mode; the label names that total.
    if (!cardMinutes.has_value() || cardMinutes.value() <= 0.0)
        return format + " estimate";
    const long total = static_cast<long>(std::floor(cardMinutes.value()));
    const std::string card = total >= 60
        ? std::to_string(total / 60) + " h" + (total % 60 ? " " + std::to_string(total % 60) + " min" : "")
        : std::to_string(total) + " min";
    return format + " estimate (card: " + card + ")";
}

double estimatedStillFrameSizeMiB(const CaptureSettings &settings, const std::string &sensorName)
{
    const int width = settings.resolution.width;
    const int height = settings.resolution.height;
    const std::string sensor = lowerAscii(sensorName);
    const bool imx477 = sensor.find("imx477") != std::string::npos;
    const bool imx577 = sensor.find("imx577") != std::string::npos;
    const bool imx294 = sensor.find("imx294") != std::string::npos;
    const bool imx283 = sensor.find("imx283") != std::string::npos;
    const bool imx585 = sensor.find("imx585") != std::string::npos;

    auto bitsPerPixelForEstimate = [&settings]() {
        if (settings.rawBitDepth == 8)
            return 8.0;
        if (settings.rawBitDepth == 10)
            return 10.0;
        if (settings.rawBitDepth == 16)
            return 16.0;
        return 12.0;
    };

    if (imx294 || imx283) {     // the IMX283 resolution is the active picture, up to 5472x3648
        const double bitsPerPixel = bitsPerPixelForEstimate();
        const double bytes =
            static_cast<double>(std::max(1, width)) *
            static_cast<double>(std::max(1, height)) *
            bitsPerPixel / 8.0;
        return std::max(1.0, (bytes * 1.08) / (1024.0 * 1024.0));
    }

    if (imx577) {
        const double bytes =
            static_cast<double>(std::max(1, width)) *
            static_cast<double>(std::max(1, height)) *
            bitsPerPixelForEstimate() / 8.0;
        return std::max(1.0, (bytes * 1.08) / (1024.0 * 1024.0));
    }

    if (imx477) {
        const double bitsPerPixel = bitsPerPixelForEstimate();
        const double bytes =
            static_cast<double>(std::max(1, width)) *
            static_cast<double>(std::max(1, height)) *
            bitsPerPixel / 8.0;
        return std::max(1.0, (bytes * 1.08) / (1024.0 * 1024.0));
    }

    if (imx585) {
        if ((width == 3856 && height == 2180) ||
            (width == 3840 && height == 2160) ||
            (width == 4056 && height == 2160) ||
            (width == 4056 && height == 3040))
            return 12.4;
        if ((width == 1928 && height == 1090) ||
            (width == 1920 && height == 1080) ||
            (width == 1332 && height == 990) ||
            (width == 2028 && height == 1080) ||
            (width == 2028 && height == 1520))
            return 3.1;
    }

    if (width == 1332 && height == 990)
        return 2.0;
    if (width == 2028 && height == 1080)
        return 3.3;
    if (width == 2028 && height == 1520)
        return 4.6;
    if ((width == 3856 && height == 2180) || (width == 3840 && height == 2160))
        return 12.4;
    if ((width == 1928 && height == 1090) || (width == 1920 && height == 1080))
        return 3.1;

    return 5.3;
}

struct NetworkSnapshot
{
    std::string transport = "Wi-Fi / Ethernet";
    std::string hostLabel = "localhost";
    std::string captureLabel = "Ethernet / Wi-Fi";
    std::string ipAddress = "Unavailable";
};

NetworkSnapshot readNetworkSnapshot(uint16_t port)
{
    NetworkSnapshot snapshot;
    ifaddrs *addresses = nullptr;
    if (::getifaddrs(&addresses) != 0)
        return snapshot;

    bool hasWifi = false;
    bool hasEthernet = false;
    std::string firstAddress;

    for (ifaddrs *entry = addresses; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET)
            continue;
        if (entry->ifa_flags & IFF_LOOPBACK)
            continue;

        char host[INET_ADDRSTRLEN]{};
        const auto *addr = reinterpret_cast<sockaddr_in *>(entry->ifa_addr);
        if (!::inet_ntop(AF_INET, &addr->sin_addr, host, sizeof(host)))
            continue;

        const std::string name = entry->ifa_name ? entry->ifa_name : "";
        if (name.rfind("wl", 0) == 0 || name.rfind("wlan", 0) == 0)
            hasWifi = true;
        if (name.rfind("en", 0) == 0 || name.rfind("eth", 0) == 0)
            hasEthernet = true;

        if (firstAddress.empty())
            firstAddress = host;
    }

    ::freeifaddrs(addresses);

    if (hasWifi && hasEthernet) {
        snapshot.transport = "Wi-Fi / Ethernet";
        snapshot.captureLabel = "Ethernet / Wi-Fi";
    } else if (hasWifi) {
        snapshot.transport = "Wi-Fi";
        snapshot.captureLabel = "Wi-Fi";
    } else if (hasEthernet) {
        snapshot.transport = "Ethernet";
        snapshot.captureLabel = "Ethernet";
    } else {
        snapshot.transport = "Local Network";
        snapshot.captureLabel = "Local Network";
    }

    if (!firstAddress.empty()) {
        snapshot.ipAddress = firstAddress;
        snapshot.hostLabel = firstAddress;
        if (port != 0 && port != 80)
            snapshot.hostLabel += ":" + std::to_string(port);
    }

    return snapshot;
}

struct DeviceSnapshot
{
    std::string piModel = "Raspberry Pi";
    std::string serialNumber = "Unavailable";
    std::string osVersion = "Unavailable";
    std::string kernelVersion = "Unavailable";
    std::string uptimeText = "Unavailable";
    std::string hostname = "Unavailable";
    std::string ramTotalText = "Unavailable";
    std::string ramAvailableText = "Unavailable";
    std::string ramUsedText = "Unavailable";
    std::string systemStorageTotalText = "Unavailable";
    std::string systemStorageFreeText = "Unavailable";
    std::string systemStorageMountPoint = "/";
};

std::string readOsPrettyName()
{
    std::ifstream input("/etc/os-release");
    std::string line;
    while (std::getline(input, line)) {
        if (line.rfind("PRETTY_NAME=", 0) != 0)
            continue;
        std::string value = line.substr(std::string("PRETTY_NAME=").size());
        value = trimAscii(value);
        if (!value.empty() && value.front() == '"' && value.back() == '"' && value.size() >= 2)
            value = value.substr(1, value.size() - 2);
        return value;
    }
    return {};
}

DeviceSnapshot readDeviceSnapshot()
{
    DeviceSnapshot snapshot;

    const std::string model = readTextFileTrimmed("/proc/device-tree/model");
    if (!model.empty())
        snapshot.piModel = model;

    std::string serial = readTextFileTrimmed("/proc/device-tree/serial-number");
    if (serial.empty()) {
        std::ifstream cpuInfo("/proc/cpuinfo");
        std::string line;
        while (std::getline(cpuInfo, line)) {
            const std::string trimmed = trimAscii(line);
            if (trimmed.rfind("Serial", 0) != 0 && trimmed.rfind("serial", 0) != 0)
                continue;
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                serial = trimAscii(line.substr(colon + 1));
                break;
            }
        }
    }
    if (!serial.empty())
        snapshot.serialNumber = serial;

    const std::string osVersion = readOsPrettyName();
    if (!osVersion.empty())
        snapshot.osVersion = osVersion;

    const std::string kernelVersion = readTextFileTrimmed("/proc/sys/kernel/osrelease");
    if (!kernelVersion.empty())
        snapshot.kernelVersion = kernelVersion;

    const std::string hostname = readTextFileTrimmed("/proc/sys/kernel/hostname");
    if (!hostname.empty())
        snapshot.hostname = hostname;

    std::ifstream uptimeFile("/proc/uptime");
    double uptimeSeconds = 0.0;
    if (uptimeFile >> uptimeSeconds)
        snapshot.uptimeText = formatUptimeHuman(static_cast<uint64_t>(std::max(0.0, uptimeSeconds)));

    const uint64_t memTotalBytes = readMemInfoValueKb("MemTotal") * 1024ull;
    const uint64_t memAvailableBytes = readMemInfoValueKb("MemAvailable") * 1024ull;
    const uint64_t memFreeBytes = readMemInfoValueKb("MemFree") * 1024ull;
    const uint64_t buffersBytes = readMemInfoValueKb("Buffers") * 1024ull;
    const uint64_t cachedBytes = readMemInfoValueKb("Cached") * 1024ull;
    const uint64_t reclaimableBytes = readMemInfoValueKb("SReclaimable") * 1024ull;
    const uint64_t shmemBytes = readMemInfoValueKb("Shmem") * 1024ull;
    uint64_t memUsedBytes = 0;
    if (memTotalBytes > 0 && memFreeBytes > 0) {
        const uint64_t reclaimableTotal = std::min<uint64_t>(
            memTotalBytes,
            memFreeBytes + buffersBytes + cachedBytes + reclaimableBytes);
        memUsedBytes = std::min<uint64_t>(
            memTotalBytes,
            memTotalBytes - reclaimableTotal + std::min<uint64_t>(memTotalBytes, shmemBytes));
    } else if (memTotalBytes > memAvailableBytes) {
        memUsedBytes = memTotalBytes - memAvailableBytes;
    }

    if (memTotalBytes > 0)
        snapshot.ramTotalText = formatBytesHuman(memTotalBytes);
    if (memAvailableBytes > 0)
        snapshot.ramAvailableText = formatBytesHuman(memAvailableBytes);
    if (memUsedBytes > 0)
        snapshot.ramUsedText = formatBytesHuman(memUsedBytes);

    std::error_code spaceEc;
    const auto rootSpace = std::filesystem::space("/", spaceEc);
    if (!spaceEc) {
        snapshot.systemStorageTotalText = formatBytesHuman(rootSpace.capacity);
        snapshot.systemStorageFreeText = formatBytesHuman(rootSpace.available);
        snapshot.systemStorageMountPoint = "/";
    }

    return snapshot;
}

std::string parseJsonStringLiteralValue(const std::string &text, size_t *pos)
{
    if (!pos || *pos >= text.size() || text[*pos] != '"')
        return {};

    ++(*pos);
    std::string value;
    while (*pos < text.size()) {
        const char ch = text[(*pos)++];
        if (ch == '"')
            return value;
        if (ch == '\\') {
            if (*pos >= text.size())
                return {};
            const char escaped = text[(*pos)++];
            switch (escaped) {
            case '"': value.push_back('"'); break;
            case '\\': value.push_back('\\'); break;
            case '/': value.push_back('/'); break;
            case 'b': value.push_back('\b'); break;
            case 'f': value.push_back('\f'); break;
            case 'n': value.push_back('\n'); break;
            case 'r': value.push_back('\r'); break;
            case 't': value.push_back('\t'); break;
            default: value.push_back(escaped); break;
            }
        } else {
            value.push_back(ch);
        }
    }

    return {};
}

std::optional<std::string> extractJsonStringField(const std::string &text, const std::string &fieldName)
{
    const std::string needle = "\"" + fieldName + "\"";
    size_t pos = 0;
    while (true) {
        pos = text.find(needle, pos);
        if (pos == std::string::npos)
            return std::nullopt;

        size_t cursor = pos + needle.size();
        while (cursor < text.size() && std::isspace(static_cast<unsigned char>(text[cursor])))
            ++cursor;
        if (cursor >= text.size() || text[cursor] != ':') {
            pos = cursor;
            continue;
        }
        ++cursor;
        while (cursor < text.size() && std::isspace(static_cast<unsigned char>(text[cursor])))
            ++cursor;
        if (cursor >= text.size() || text[cursor] != '"') {
            pos = cursor;
            continue;
        }

        const std::string value = parseJsonStringLiteralValue(text, &cursor);
        if (!value.empty() || (cursor > 0 && text[cursor - 1] == '"'))
            return value;
        return std::nullopt;
    }
}

std::string urlEncodeComponent(const std::string &value)
{
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (const unsigned char ch : value) {
        if ((ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out << static_cast<char>(ch);
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return out.str();
}

std::string urlDecodeComponent(const std::string &value)
{
    std::string decoded;
    decoded.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (ch == '%' && i + 2 < value.size()) {
            const auto hexValue = value.substr(i + 1, 2);
            char *end = nullptr;
            const long parsed = std::strtol(hexValue.c_str(), &end, 16);
            if (end && *end == '\0') {
                decoded.push_back(static_cast<char>(parsed));
                i += 2;
                continue;
            }
        }
        decoded.push_back(ch == '+' ? ' ' : ch);
    }
    return decoded;
}

std::optional<std::string> queryParameterValue(const std::string &query, const std::string &key)
{
    size_t start = 0;
    while (start <= query.size()) {
        const size_t end = query.find('&', start);
        const std::string part = query.substr(start, end == std::string::npos ? std::string::npos : end - start);
        const size_t eq = part.find('=');
        const std::string rawKey = eq == std::string::npos ? part : part.substr(0, eq);
        if (urlDecodeComponent(rawKey) == key) {
            const std::string rawValue = eq == std::string::npos ? std::string() : part.substr(eq + 1);
            return urlDecodeComponent(rawValue);
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return std::nullopt;
}

std::vector<std::string> queryParameterValues(const std::string &query, const std::string &key)
{
    std::vector<std::string> values;
    size_t start = 0;
    while (start <= query.size()) {
        const size_t end = query.find('&', start);
        const std::string part = query.substr(start, end == std::string::npos ? std::string::npos : end - start);
        const size_t eq = part.find('=');
        const std::string rawKey = eq == std::string::npos ? part : part.substr(0, eq);
        if (urlDecodeComponent(rawKey) == key) {
            const std::string rawValue = eq == std::string::npos ? std::string() : part.substr(eq + 1);
            values.push_back(urlDecodeComponent(rawValue));
        }
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return values;
}

bool isSafePresetFileName(const std::string &fileName)
{
    return !fileName.empty() &&
           fileName.find('/') == std::string::npos &&
           fileName.find('\\') == std::string::npos &&
           fileName.find("..") == std::string::npos &&
           fileName.size() >= std::strlen(".apertar-preset.json") &&
           fileName.rfind(".apertar-preset.json") == fileName.size() - std::strlen(".apertar-preset.json");
}

std::string toLowerAsciiCopy(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string stripPresetFileSuffix(std::string fileName)
{
    static const std::string suffix = ".apertar-preset.json";
    if (fileName.size() >= suffix.size() &&
        fileName.rfind(suffix) == fileName.size() - suffix.size()) {
        fileName.resize(fileName.size() - suffix.size());
    }
    return fileName;
}

std::string sanitizePresetFileStem(std::string name)
{
    name = trimAscii(name);
    if (name.empty())
        name = "Preset";

    static const std::string invalidCharacters = "\\/:*?\"<>|";
    for (char &ch : name) {
        if (invalidCharacters.find(ch) != std::string::npos || ch == '\n' || ch == '\r')
            ch = '_';
    }

    std::string simplified;
    simplified.reserve(name.size());
    bool previousSpace = false;
    for (const unsigned char ch : name) {
        if (std::isspace(ch)) {
            if (!previousSpace) {
                simplified.push_back(' ');
                previousSpace = true;
            }
        } else {
            simplified.push_back(static_cast<char>(ch));
            previousSpace = false;
        }
    }

    simplified = trimAscii(simplified);
    return simplified.empty() ? std::string("Preset") : simplified;
}

std::vector<std::filesystem::path> presetDirectoryCandidates()
{
    std::vector<std::filesystem::path> candidates;
    if (const char *xdgData = std::getenv("XDG_DATA_HOME"); xdgData && *xdgData) {
        candidates.emplace_back(std::filesystem::path(xdgData) / "Apertar-UI" / "presets");
        candidates.emplace_back(std::filesystem::path(xdgData) / "ApertarUI" / "presets");
    }

    if (const char *home = std::getenv("HOME"); home && *home) {
        const std::filesystem::path homePath(home);
        candidates.emplace_back(homePath / ".local" / "share" / "Apertar-UI" / "presets");
        candidates.emplace_back(homePath / ".local" / "share" / "ApertarUI" / "presets");
        candidates.emplace_back(homePath / ".config" / "CinePi" / "UI" / "presets");
    }

    std::vector<std::filesystem::path> unique;
    std::set<std::string> seen;
    std::error_code ec;
    for (const auto &candidate : candidates) {
        const auto normalized = std::filesystem::weakly_canonical(candidate, ec);
        const std::string key = ec ? candidate.lexically_normal().string() : normalized.string();
        ec.clear();
        if (seen.insert(key).second)
            unique.push_back(candidate);
    }
    return unique;
}

std::filesystem::path preferredPresetDirectory()
{
    std::error_code ec;
    for (const auto &candidate : presetDirectoryCandidates()) {
        if (std::filesystem::exists(candidate, ec) && std::filesystem::is_directory(candidate, ec))
            return candidate;
        ec.clear();
    }

    if (const char *xdgData = std::getenv("XDG_DATA_HOME"); xdgData && *xdgData)
        return std::filesystem::path(xdgData) / "Apertar-UI" / "presets";

    if (const char *home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".local" / "share" / "Apertar-UI" / "presets";

    return std::filesystem::current_path() / "presets";
}

struct PresetFileEntry
{
    std::filesystem::path path;
    std::string fileName;
    std::string displayName;
    uint64_t sizeBytes = 0;
    std::string sizeText = "0 B";
    std::string modifiedText = "Unknown";
    std::string downloadUrl;
};

std::string formatFileTimestampHuman(const std::filesystem::file_time_type &timestamp)
{
    const auto systemPoint = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        timestamp - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    const std::time_t tt = std::chrono::system_clock::to_time_t(systemPoint);
    std::tm localTm{};
#if defined(_WIN32)
    localtime_s(&localTm, &tt);
#else
    localtime_r(&tt, &localTm);
#endif
    char buffer[32]{};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &localTm) == 0)
        return "Unknown";
    return buffer;
}

// What the Config page may send before the store sees it. Empty, too large and binary texts never get that far.
bool checkHardwareConfigText(const std::string &text, std::string *errorMessage)
{
    if (trimAscii(text).empty()) {
        if (errorMessage)
            *errorMessage = "Config file cannot be empty.";
        return false;
    }

    if (text.size() > kMaxEditableHardwareConfigBytes) {
        if (errorMessage)
            *errorMessage = "Config file is too large.";
        return false;
    }

    if (text.find('\0') != std::string::npos) {
        if (errorMessage)
            *errorMessage = "Config file contains invalid binary data.";
        return false;
    }

    return true;
}

std::string presetDisplayNameForFile(const std::filesystem::path &path)
{
    const std::string payload = readTextFileRaw(path);
    if (!payload.empty()) {
        if (const auto name = extractJsonStringField(payload, "name")) {
            const std::string trimmed = trimAscii(*name);
            if (!trimmed.empty())
                return trimmed;
        }
    }

    std::string fallback = path.filename().string();
    const std::string suffix = ".apertar-preset.json";
    if (fallback.size() > suffix.size() &&
        fallback.rfind(suffix) == fallback.size() - suffix.size()) {
        fallback.resize(fallback.size() - suffix.size());
    }
    return fallback.empty() ? "Preset" : fallback;
}

std::vector<PresetFileEntry> discoverPresetFiles()
{
    std::vector<PresetFileEntry> presets;
    std::set<std::string> seenPaths;
    std::error_code ec;

    for (const auto &directory : presetDirectoryCandidates()) {
        if (!std::filesystem::exists(directory, ec) || !std::filesystem::is_directory(directory, ec)) {
            ec.clear();
            continue;
        }

        for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
            if (ec)
                break;
            if (!entry.is_regular_file(ec)) {
                ec.clear();
                continue;
            }

            const std::string fileName = entry.path().filename().string();
            if (!isSafePresetFileName(fileName))
                continue;

            const auto canonical = std::filesystem::weakly_canonical(entry.path(), ec);
            const std::string key = ec ? entry.path().lexically_normal().string() : canonical.string();
            ec.clear();
            if (!seenPaths.insert(key).second)
                continue;

            PresetFileEntry preset;
            preset.path = entry.path();
            preset.fileName = fileName;
            preset.displayName = presetDisplayNameForFile(entry.path());
            preset.sizeBytes = entry.file_size(ec);
            ec.clear();
            preset.sizeText = formatBytesHuman(preset.sizeBytes);
            preset.modifiedText = formatFileTimestampHuman(entry.last_write_time(ec));
            ec.clear();
            preset.downloadUrl = "/api/presets/download/" + urlEncodeComponent(fileName);
            presets.push_back(std::move(preset));
        }
    }

    std::sort(presets.begin(), presets.end(), [](const PresetFileEntry &lhs, const PresetFileEntry &rhs) {
        std::string left = lhs.displayName;
        std::string right = rhs.displayName;
        std::transform(left.begin(), left.end(), left.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        std::transform(right.begin(), right.end(), right.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (left != right)
            return left < right;
        return lhs.fileName < rhs.fileName;
    });

    return presets;
}

// T47: playback state shared by the routes, the media watcher and handleCommand. File scope, so the
// header does not pull in the readers (a header change rebuilds every user of ApertarCoreApp.hpp).
int64_t playbackNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

playback::PlaybackYield &playbackYield()
{
    static playback::PlaybackYield yield;
    return yield;
}

// True while the yield window is open: a take, a capture, a media test, standby or an eject is starting.
bool playbackYieldActive()
{
    return playbackYield().active(playbackNowMs());
}

playback::ClipFactsCache &clipFactsCache()
{
    static playback::ClipFactsCache cache(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    return cache;
}

struct MediaLibraryItem
{
    std::string id;
    std::string kind;
    std::string category;
    std::string type;
    std::string name;
    uint64_t sizeBytes = 0;
    std::string sizeText = "0 B";
    uint64_t fileCount = 0;
    uint64_t frameCount = 0;
    std::string durationText = "--";
    std::string fpsText = "-- FPS";
    std::string modifiedText = "Unknown";
    int64_t modifiedMs = 0;
    std::filesystem::file_time_type modifiedTime{};
    std::string downloadUrl;
    // T47: what the clip's own files say (a cDNG folder with a readable first frame).
    std::string format;             // "cdng", or empty
    std::string formatLabel;
    bool playable = false;
    double fps = 0.0;
    bool fpsFallback = false;
    std::string shotDateText;
    int64_t shotMs = 0;
    uint64_t firstNumber = 0, lastNumber = 0, missingFrames = 0, emptyFrames = 0;
    bool ramp = false;
    bool hasAudio = false;
    std::string token;
    std::string timecodeStart;      // the recorded start timecode of the first frame (R1)
};

// Media trim helpers (see ApertarCoreApp::trimMedia).
int64_t trimNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// APERTAR_MEDIA_TRIM=0 forces the trim off, whatever the setting says.
bool mediaTrimEnvOff()
{
    const char *env = std::getenv("APERTAR_MEDIA_TRIM");
    return env && env[0] == '0';
}

uint64_t mediaFreeBytesNow(const std::string &path)
{
    struct statvfs vfs {};
    if (::statvfs(path.c_str(), &vfs) != 0)
        return 0;
    return static_cast<uint64_t>(vfs.f_bavail) * static_cast<uint64_t>(vfs.f_frsize);
}

// Runs "sudo -n helper mountpoint"; the pid is published so another thread can end it. Returns the exit code or -1.
int runTrimHelperProcess(const std::string &helper, const std::string &mountPoint, std::atomic<pid_t> &pidOut,
                         std::string &output)
{
    int fds[2];
    if (::pipe(fds) != 0)
        return -1;
    const pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        ::dup2(fds[1], STDOUT_FILENO);
        ::dup2(fds[1], STDERR_FILENO);
        ::close(fds[0]);
        ::close(fds[1]);
        ::execl("/usr/bin/sudo", "sudo", "-n", helper.c_str(), mountPoint.c_str(), static_cast<char *>(nullptr));
        ::_exit(127);
    }
    ::close(fds[1]);
    pidOut.store(pid);
    std::array<char, 1024> buffer{};
    while (true) {
        const ssize_t n = ::read(fds[0], buffer.data(), buffer.size());
        if (n > 0)
            output.append(buffer.data(), static_cast<size_t>(n));
        else if (n < 0 && errno == EINTR)
            continue;
        else
            break;
    }
    ::close(fds[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    pidOut.store(0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// Q23: a delete in progress is visible to handleCommand, which refuses a take until it is done.
struct MediaDeleteScope
{
    explicit MediaDeleteScope(std::atomic<bool> &flag) : flag_(flag) { flag_.store(true); }
    ~MediaDeleteScope() { flag_.store(false); }
    MediaDeleteScope(const MediaDeleteScope &) = delete;
    MediaDeleteScope &operator=(const MediaDeleteScope &) = delete;
    std::atomic<bool> &flag_;
};

struct MediaSelection
{
    std::string kind;
    std::string id;
};

struct MediaDeletionTargets
{
    std::vector<std::filesystem::path> folders;
    std::vector<std::filesystem::path> files;
};

bool isSafeMediaRelativeId(const std::string &id)
{
    if (id.empty() || id.front() == '/' || id.find('\\') != std::string::npos || id.find('\0') != std::string::npos)
        return false;

    std::filesystem::path path(id);
    if (path.is_absolute())
        return false;

    for (const auto &part : path) {
        const std::string segment = part.string();
        if (segment.empty() || segment == "." || segment == "..")
            return false;
    }
    return true;
}

// SD backup images in the media root: Apertar_SD_<digits and underscores>.img.xz, a plain file name.
bool isSdBackupImageName(const std::string &name)
{
    // Apertar_SD_<digits and _>.img.xz, or .img (a backup without compression). A running backup writes .part names.
    static const std::string prefix = "Apertar_SD_";
    auto endsWith = [&](const std::string &suffix) {
        return name.size() > prefix.size() + suffix.size() &&
               name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    const size_t suffixSize = endsWith(".img.xz") ? 7 : (endsWith(".img") ? 4 : 0);
    if (suffixSize == 0 || name.compare(0, prefix.size(), prefix) != 0)
        return false;
    for (size_t i = prefix.size(); i < name.size() - suffixSize; ++i) {
        if (!std::isdigit(static_cast<unsigned char>(name[i])) && name[i] != '_')
            return false;
    }
    return true;
}

// The image file for `id` directly in the media root, or nullopt.
std::optional<std::filesystem::path> sdBackupImagePath(const std::filesystem::path &mediaRoot, const std::string &id)
{
    if (!isSdBackupImageName(id))
        return std::nullopt;
    const std::filesystem::path path = mediaRoot / id;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path, ec)) || ec)
        return std::nullopt;
    return path;
}

// All images in the media root, newest name (the name holds the timestamp) first.
std::vector<std::pair<std::string, uint64_t>> listSdBackupImages(const std::filesystem::path &mediaRoot)
{
    std::vector<std::pair<std::string, uint64_t>> images;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(mediaRoot, ec)) {
        if (ec)
            break;
        const std::string name = entry.path().filename().string();
        if (!isSdBackupImageName(name) || !entry.is_regular_file(ec) || ec) {
            ec.clear();
            continue;
        }
        const uintmax_t size = entry.file_size(ec);
        if (ec) {
            ec.clear();
            continue;
        }
        images.emplace_back(name, static_cast<uint64_t>(size));
    }
    std::sort(images.begin(), images.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    return images;
}

std::vector<MediaSelection> mediaSelectionsFromQuery(const std::string &query, std::string *errorMessage)
{
    std::vector<MediaSelection> selections;
    std::set<std::string> seen;
    for (const std::string &value : queryParameterValues(query, "item")) {
        const size_t separator = value.find(':');
        if (separator == std::string::npos) {
            if (errorMessage)
                *errorMessage = "Selected media item is invalid.";
            return {};
        }

        MediaSelection selection;
        selection.kind = value.substr(0, separator);
        selection.id = value.substr(separator + 1);

        if ((selection.kind != "folder" && selection.kind != "still" && selection.kind != "image") || !isSafeMediaRelativeId(selection.id)) {
            if (errorMessage)
                *errorMessage = "Selected media item is invalid.";
            return {};
        }

        const std::string key = selection.kind + "\n" + selection.id;
        if (seen.insert(key).second)
            selections.push_back(std::move(selection));
    }

    if (selections.empty() && errorMessage)
        *errorMessage = "Select at least one media item.";

    return selections;
}

bool pathIsInsideRoot(const std::filesystem::path &root, const std::filesystem::path &candidate)
{
    std::error_code ec;
    const std::filesystem::path canonicalRoot = std::filesystem::weakly_canonical(root, ec);
    if (ec || canonicalRoot.empty())
        return false;
    ec.clear();

    const std::filesystem::path canonicalCandidate = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || canonicalCandidate.empty())
        return false;

    auto rootIt = canonicalRoot.begin();
    auto candidateIt = canonicalCandidate.begin();
    for (; rootIt != canonicalRoot.end(); ++rootIt, ++candidateIt) {
        if (candidateIt == canonicalCandidate.end() || *rootIt != *candidateIt)
            return false;
    }
    return true;
}

std::vector<std::filesystem::path> lutPreviewSearchDirectories(const std::string &mediaRoot)
{
    std::vector<std::filesystem::path> directories;
    directories.emplace_back("/home/pi/LUTs");
    if (!mediaRoot.empty())
        directories.emplace_back(std::filesystem::path(mediaRoot) / "LUTs");
    directories.emplace_back("/media/RAW/LUTs");

    std::error_code ec;
    const std::filesystem::path mediaDirectory("/media");
    if (std::filesystem::exists(mediaDirectory, ec) && std::filesystem::is_directory(mediaDirectory, ec)) {
        for (const auto &entry : std::filesystem::directory_iterator(mediaDirectory, ec)) {
            if (ec)
                break;
            if (entry.is_directory(ec))
                directories.push_back(entry.path() / "LUTs");
        }
    }

    std::vector<std::filesystem::path> unique;
    std::set<std::string> seen;
    for (const auto &directory : directories) {
        std::error_code canonicalError;
        const std::filesystem::path clean = std::filesystem::weakly_canonical(directory, canonicalError);
        const std::string key = (canonicalError ? directory.lexically_normal() : clean).string();
        if (!key.empty() && seen.insert(key).second)
            unique.push_back(canonicalError ? directory.lexically_normal() : clean);
    }
    return unique;
}

std::vector<std::string> discoverLutPreviewFiles(const std::string &mediaRoot)
{
    std::vector<std::string> files;
    std::set<std::string> seen;

    for (const auto &directory : lutPreviewSearchDirectories(mediaRoot)) {
        std::error_code ec;
        if (!std::filesystem::exists(directory, ec) || !std::filesystem::is_directory(directory, ec))
            continue;

        for (const auto &entry : std::filesystem::directory_iterator(directory, ec)) {
            if (ec)
                break;
            if (!entry.is_regular_file(ec))
                continue;

            const std::string extension = lowerAscii(entry.path().extension().string());
            if (extension != ".cube")
                continue;

            std::error_code canonicalError;
            const std::filesystem::path clean = std::filesystem::weakly_canonical(entry.path(), canonicalError);
            const std::string path = (canonicalError ? entry.path().lexically_normal() : clean).string();
            if (!path.empty() && seen.insert(path).second)
                files.push_back(path);
        }
    }

    std::sort(files.begin(), files.end());
    return files;
}

bool lutPreviewFileAllowed(const std::string &mediaRoot, const std::string &value)
{
    const std::filesystem::path requested = std::filesystem::path(trimAscii(value)).lexically_normal();
    if (requested.empty())
        return false;

    std::error_code ec;
    const std::filesystem::path requestedCanonical = std::filesystem::weakly_canonical(requested, ec);
    if (ec)
        return false;
    const std::string requestedPath = requestedCanonical.string();

    const std::vector<std::string> options = discoverLutPreviewFiles(mediaRoot);
    return std::find(options.begin(), options.end(), requestedPath) != options.end();
}

// set_lut_preview_file with a value that is no path, and the lut_<name> buttons. next / previous step through the
// files in the order the LUT list shows them, and wrap. A name picks the file whose name is it (with or without .cube,
// any case, or written as an action token: "Rec709 v2.4.cube" is rec709_v2_4); failing that, the one file whose
// token holds it ("logc4"). Several matches pick none.
std::optional<std::string> resolveLutPreviewFile(const std::string &mediaRoot, const std::string &current,
                                                 const std::string &value, std::string *error)
{
    const std::vector<std::string> files = discoverLutPreviewFiles(mediaRoot);
    if (files.empty()) {
        *error = "No .cube files found. Put them in /home/pi/LUTs or in a LUTs folder on the media.";
        return std::nullopt;
    }
    const std::string wanted = trimAscii(value);
    const std::string lower = lowerAscii(wanted);
    if (lower == "next" || lower == "previous") {
        const auto at = std::find(files.begin(), files.end(), current);
        if (at == files.end())
            return lower == "next" ? files.front() : files.back();
        const size_t index = static_cast<size_t>(at - files.begin());
        return files[(index + (lower == "next" ? 1 : files.size() - 1)) % files.size()];
    }
    const std::string token = hardware::actions::normalizeToken(wanted);
    std::vector<std::string> exact;
    std::vector<std::string> partial;
    for (const auto &file : files) {
        const std::filesystem::path path(file);
        const std::string stemToken = hardware::actions::normalizeToken(path.stem().string());
        if (lowerAscii(path.filename().string()) == lower || lowerAscii(path.stem().string()) == lower || stemToken == token)
            exact.push_back(file);
        else if (!token.empty() && stemToken.find(token) != std::string::npos)
            partial.push_back(file);
    }
    const std::vector<std::string> &matches = exact.empty() ? partial : exact;
    if (matches.size() == 1)
        return matches.front();
    *error = matches.empty()
        ? "No LUT file matches '" + wanted + "'."
        : std::to_string(matches.size()) + " LUT files match '" + wanted + "'. Give more of the name, or the full path.";
    return std::nullopt;
}

// set_prores_color_profile / set_cdng_preview_color_profile next|previous: the order of the WebUI's Color profile menu.
ProresColorProfile steppedColorProfile(ProresColorProfile current, bool forward)
{
    static constexpr ProresColorProfile kOrder[] = {
        ProresColorProfile::Standard, ProresColorProfile::ArriLogC4, ProresColorProfile::SonySLog3,
        ProresColorProfile::P3D60Linear, ProresColorProfile::DavinciIntermediate,
    };
    constexpr size_t count = std::size(kOrder);
    size_t index = 0;
    while (index < count && kOrder[index] != current)
        ++index;
    if (index == count)
        return kOrder[0];
    return kOrder[(index + (forward ? 1 : count - 1)) % count];
}

std::optional<std::filesystem::path> resolveMediaLibraryPath(const std::filesystem::path &mediaRoot,
                                                             const std::string &id)
{
    if (!isSafeMediaRelativeId(id))
        return std::nullopt;

    std::error_code ec;
    if (!std::filesystem::exists(mediaRoot, ec) || !std::filesystem::is_directory(mediaRoot, ec))
        return std::nullopt;
    ec.clear();

    const std::filesystem::path candidate = mediaRoot / std::filesystem::path(id);
    if (!std::filesystem::exists(candidate, ec) || !pathIsInsideRoot(mediaRoot, candidate))
        return std::nullopt;
    return candidate;
}

bool hasStillImageExtension(const std::filesystem::path &path)
{
    const std::string ext = toLowerAsciiCopy(path.extension().string());
    return ext == ".dng" || ext == ".jpg" || ext == ".jpeg" ||
           ext == ".png" || ext == ".tif" || ext == ".tiff";
}

bool hasAudioExtension(const std::filesystem::path &path)
{
    return toLowerAsciiCopy(path.extension().string()) == ".wav";
}

bool hasClipContainerExtension(const std::filesystem::path &path)
{
    const std::string ext = toLowerAsciiCopy(path.extension().string());
    return ext == ".mp4" || ext == ".m4v" || ext == ".mov" || ext == ".mlv";
}

std::string clipContainerTypeLabel(const std::filesystem::path &path)
{
    const std::string ext = toLowerAsciiCopy(path.extension().string());
    const std::string name = toLowerAsciiCopy(path.filename().string());
    if (ext == ".mlv")
        return "MLV Clip";
    // The take's own container is <folder>.<ext> (any clip name template); older takes are told by the prefix.
    const bool ownContainer = toLowerAsciiCopy(path.stem().string()) == toLowerAsciiCopy(path.parent_path().filename().string());
    if (ext == ".mov" && (ownContainer || name.rfind("prores_", 0) == 0))
        return "ProRes Clip";
    if (ext == ".mp4" && (ownContainer || name.rfind("h264_", 0) == 0))
        return "H.264 Clip";
    return "Video Clip";
}

std::string stillFormatNameForExtension(const std::filesystem::path &path)
{
    const std::string ext = toLowerAsciiCopy(path.extension().string());
    if (ext == ".jpg" || ext == ".jpeg")
        return "JPEG";
    if (ext == ".png")
        return "PNG";
    if (ext == ".tif" || ext == ".tiff")
        return "TIFF";
    return "DNG";
}

std::string stillTypeLabelForFiles(const std::vector<std::filesystem::path> &files)
{
    std::vector<std::string> formats;
    for (const auto &file : files) {
        const std::string format = stillFormatNameForExtension(file);
        if (std::find(formats.begin(), formats.end(), format) == formats.end())
            formats.push_back(format);
    }

    const auto formatRank = [](const std::string &format) {
        if (format == "DNG")
            return 0;
        if (format == "JPEG")
            return 1;
        if (format == "PNG")
            return 2;
        if (format == "TIFF")
            return 3;
        return 4;
    };
    std::sort(formats.begin(), formats.end(), [&](const std::string &lhs, const std::string &rhs) {
        return formatRank(lhs) < formatRank(rhs);
    });

    if (formats.empty())
        return "Still";

    std::ostringstream out;
    for (size_t i = 0; i < formats.size(); ++i) {
        if (i > 0)
            out << " + ";
        out << formats[i];
    }
    out << " Still";
    return out.str();
}

std::string durationTextForFrameCount(uint64_t frameCount, double fps)
{
    if (frameCount == 0 || fps <= 0.0)
        return "--";

    const uint64_t totalSeconds = static_cast<uint64_t>(
        std::max(0.0, std::round(static_cast<double>(frameCount) / fps)));
    const uint64_t hours = totalSeconds / 3600;
    const uint64_t minutes = (totalSeconds % 3600) / 60;
    const uint64_t seconds = totalSeconds % 60;

    std::ostringstream out;
    out << std::setfill('0');
    if (hours > 0)
        out << hours << ':' << std::setw(2) << minutes << ':' << std::setw(2) << seconds;
    else
        out << std::setw(2) << minutes << ':' << std::setw(2) << seconds;
    return out.str();
}

std::string durationTextForSeconds(double seconds)
{
    if (seconds <= 0.0)
        return "--";

    const uint64_t totalSeconds = static_cast<uint64_t>(std::max(0.0, std::round(seconds)));
    const uint64_t hours = totalSeconds / 3600;
    const uint64_t minutes = (totalSeconds % 3600) / 60;
    const uint64_t secs = totalSeconds % 60;

    std::ostringstream out;
    out << std::setfill('0');
    if (hours > 0)
        out << hours << ':' << std::setw(2) << minutes << ':' << std::setw(2) << secs;
    else
        out << std::setw(2) << minutes << ':' << std::setw(2) << secs;
    return out.str();
}

// T51: the format of a WAV (one RIFF parser for the length and for the SOUND row).
struct WavFormat
{
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    uint64_t dataBytes = 0;
    double seconds() const
    {
        const uint64_t bytesPerSecond = uint64_t(sampleRate) * channels * (bitsPerSample / 8);
        return bytesPerSecond ? double(dataBytes) / double(bytesPerSecond) : 0.0;
    }
};

std::optional<WavFormat> wavFormatForFile(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return std::nullopt;

    auto readU16 = [](const char *bytes) -> uint16_t {
        return static_cast<uint16_t>(static_cast<unsigned char>(bytes[0])) |
               static_cast<uint16_t>(static_cast<unsigned char>(bytes[1]) << 8);
    };
    auto readU32 = [](const char *bytes) -> uint32_t {
        return static_cast<uint32_t>(static_cast<unsigned char>(bytes[0])) |
               (static_cast<uint32_t>(static_cast<unsigned char>(bytes[1])) << 8) |
               (static_cast<uint32_t>(static_cast<unsigned char>(bytes[2])) << 16) |
               (static_cast<uint32_t>(static_cast<unsigned char>(bytes[3])) << 24);
    };

    char riff[12]{};
    input.read(riff, sizeof(riff));
    if (input.gcount() != static_cast<std::streamsize>(sizeof(riff)) ||
        (std::memcmp(riff, "RIFF", 4) != 0 && std::memcmp(riff, "RF64", 4) != 0) ||
        std::memcmp(riff + 8, "WAVE", 4) != 0) {
        return std::nullopt;
    }

    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    uint64_t dataBytes = 0;
    uint64_t rf64DataBytes = 0;

    while (input.good()) {
        char chunkId[4]{};
        std::array<char, 4> sizeBytes{};
        input.read(chunkId, sizeof(chunkId));
        input.read(sizeBytes.data(), static_cast<std::streamsize>(sizeBytes.size()));
        if (input.gcount() != static_cast<std::streamsize>(sizeBytes.size()))
            break;

        const uint32_t chunkSize = readU32(sizeBytes.data());
        const std::streampos chunkDataStart = input.tellg();
        if (std::memcmp(chunkId, "ds64", 4) == 0 && chunkSize >= 28) {
            std::array<char, 28> ds64{};
            input.read(ds64.data(), ds64.size());
            if (input.gcount() == 28) rf64DataBytes = readU32(ds64.data() + 8) | (uint64_t(readU32(ds64.data() + 12)) << 32);
        } else if (std::memcmp(chunkId, "fmt ", 4) == 0 && chunkSize >= 16) {
            std::array<char, 16> fmt{};
            input.read(fmt.data(), static_cast<std::streamsize>(fmt.size()));
            if (input.gcount() != static_cast<std::streamsize>(fmt.size()))
                break;
            channels = readU16(fmt.data() + 2);
            sampleRate = readU32(fmt.data() + 4);
            bitsPerSample = readU16(fmt.data() + 14);
        } else if (std::memcmp(chunkId, "data", 4) == 0) {
            dataBytes = chunkSize == 0xffffffffu && rf64DataBytes ? rf64DataBytes : chunkSize;
        }

        if (channels > 0 && sampleRate > 0 && bitsPerSample > 0 && dataBytes > 0)
            break;

        input.seekg(chunkDataStart + static_cast<std::streamoff>(chunkSize + (chunkSize % 2)), std::ios::beg);
    }

    const uint32_t bytesPerSecond = sampleRate * channels * (bitsPerSample / 8);
    if (bytesPerSecond == 0 || dataBytes == 0)
        return std::nullopt;
    return WavFormat{channels, sampleRate, bitsPerSample, dataBytes};
}

std::string wavDurationTextForFile(const std::filesystem::path &path)
{
    const auto format = wavFormatForFile(path);
    return format ? durationTextForSeconds(format->seconds()) : "--";
}

// "24-bit 48 kHz stereo", the SOUND row.
std::string wavSoundText(const WavFormat &format)
{
    std::ostringstream out;
    out << format.bitsPerSample << "-bit " << (format.sampleRate / 1000.0) << " kHz "
        << (format.channels == 1 ? "mono" : (format.channels == 2 ? "stereo" : std::to_string(format.channels) + " channels"));
    return out.str();
}

std::string wavDurationTextForFolder(const std::filesystem::path &folder)
{
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(folder, ec)) {
        if (ec)
            break;
        if (entry.is_regular_file(ec) && hasAudioExtension(entry.path()))
            return wavDurationTextForFile(entry.path());
        ec.clear();
    }
    return "--";
}

int64_t fileTimeToUnixMilliseconds(const std::filesystem::file_time_type &timestamp)
{
    const auto systemPoint = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        timestamp - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        systemPoint.time_since_epoch()).count();
}

struct MediaPathStats
{
    uint64_t sizeBytes = 0;
    uint64_t fileCount = 0;
    uint64_t frameCount = 0;
    std::filesystem::file_time_type modifiedTime{};
    bool modifiedValid = false;
};

void updateMediaModifiedTime(MediaPathStats *stats, const std::filesystem::file_time_type &time)
{
    if (!stats)
        return;
    if (!stats->modifiedValid || time > stats->modifiedTime) {
        stats->modifiedTime = time;
        stats->modifiedValid = true;
    }
}

MediaPathStats mediaStatsForFileList(const std::vector<std::filesystem::path> &files)
{
    MediaPathStats stats;
    std::error_code ec;
    for (const auto &file : files) {
        if (!std::filesystem::is_regular_file(file, ec)) {
            ec.clear();
            continue;
        }
        stats.sizeBytes += static_cast<uint64_t>(std::filesystem::file_size(file, ec));
        ec.clear();
        stats.fileCount += 1;
        if (hasStillImageExtension(file))
            stats.frameCount += 1;
        updateMediaModifiedTime(&stats, std::filesystem::last_write_time(file, ec));
        ec.clear();
    }
    return stats;
}

MediaPathStats mediaStatsForPath(const std::filesystem::path &path)
{
    MediaPathStats stats;
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) {
        stats.sizeBytes = static_cast<uint64_t>(std::filesystem::file_size(path, ec));
        ec.clear();
        stats.fileCount = 1;
        if (hasStillImageExtension(path))
            stats.frameCount = 1;
        updateMediaModifiedTime(&stats, std::filesystem::last_write_time(path, ec));
        return stats;
    }
    ec.clear();

    if (!std::filesystem::is_directory(path, ec))
        return stats;
    updateMediaModifiedTime(&stats, std::filesystem::last_write_time(path, ec));
    ec.clear();

    for (const auto &entry : std::filesystem::recursive_directory_iterator(
             path, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec)) {
            ec.clear();
            continue;
        }
        stats.sizeBytes += static_cast<uint64_t>(entry.file_size(ec));
        ec.clear();
        stats.fileCount += 1;
        if (hasStillImageExtension(entry.path()))
            stats.frameCount += 1;
        updateMediaModifiedTime(&stats, entry.last_write_time(ec));
        ec.clear();
    }
    return stats;
}

std::vector<std::filesystem::path> stillGroupFilesForId(const std::filesystem::path &mediaRoot,
                                                        const std::string &id)
{
    if (!isSafeMediaRelativeId(id))
        return {};

    const std::filesystem::path relative(id);
    auto it = relative.begin();
    if (it == relative.end() || it->string() != "Photos")
        return {};
    ++it;
    if (it == relative.end())
        return {};
    const std::string stem = it->string();
    ++it;
    if (it != relative.end() || stem.empty())
        return {};

    const std::filesystem::path photosDir = mediaRoot / "Photos";
    if (!pathIsInsideRoot(mediaRoot, photosDir))
        return {};

    std::vector<std::filesystem::path> files;
    std::error_code ec;
    if (!std::filesystem::exists(photosDir, ec) || !std::filesystem::is_directory(photosDir, ec))
        return files;
    ec.clear();

    const std::string wantedStem = toLowerAsciiCopy(stem);
    for (const auto &entry : std::filesystem::directory_iterator(photosDir, ec)) {
        if (ec)
            break;
        if (!entry.is_regular_file(ec) || !hasStillImageExtension(entry.path())) {
            ec.clear();
            continue;
        }
        if (toLowerAsciiCopy(entry.path().stem().string()) == wantedStem &&
            pathIsInsideRoot(mediaRoot, entry.path())) {
            files.push_back(entry.path());
        }
        ec.clear();
    }

    std::sort(files.begin(), files.end(), [](const auto &lhs, const auto &rhs) {
        return lhs.filename().string() < rhs.filename().string();
    });
    return files;
}

std::optional<std::vector<std::string>> mediaSelectionZipEntries(const std::filesystem::path &mediaRoot,
                                                                 const std::vector<MediaSelection> &selections,
                                                                 std::string *errorMessage)
{
    std::vector<std::string> relativeEntries;
    std::set<std::string> seenEntries;
    std::error_code ec;

    for (const MediaSelection &selection : selections) {
        if (selection.kind == "folder") {
            const auto itemPath = resolveMediaLibraryPath(mediaRoot, selection.id);
            if (!itemPath || !std::filesystem::is_directory(*itemPath, ec)) {
                if (errorMessage)
                    *errorMessage = "Selected media item not found.";
                return std::nullopt;
            }
            ec.clear();

            const auto relative = std::filesystem::relative(*itemPath, mediaRoot, ec);
            if (ec || relative.empty()) {
                if (errorMessage)
                    *errorMessage = "Could not prepare selected media.";
                return std::nullopt;
            }
            ec.clear();

            const std::string entry = relative.lexically_normal().string();
            if (isSafeMediaRelativeId(entry) && seenEntries.insert(entry).second)
                relativeEntries.push_back(entry);
            continue;
        }

        if (selection.kind == "image") {
            if (!sdBackupImagePath(mediaRoot, selection.id)) {
                if (errorMessage)
                    *errorMessage = "Selected SD image not found.";
                return std::nullopt;
            }
            if (seenEntries.insert(selection.id).second)
                relativeEntries.push_back(selection.id);
            continue;
        }

        if (selection.kind == "still") {
            const std::vector<std::filesystem::path> files = stillGroupFilesForId(mediaRoot, selection.id);
            if (files.empty()) {
                if (errorMessage)
                    *errorMessage = "Selected still not found.";
                return std::nullopt;
            }

            for (const auto &file : files) {
                const auto relative = std::filesystem::relative(file, mediaRoot, ec);
                if (ec || relative.empty() || !pathIsInsideRoot(mediaRoot, file)) {
                    if (errorMessage)
                        *errorMessage = "Could not prepare selected still.";
                    return std::nullopt;
                }
                ec.clear();

                const std::string entry = relative.lexically_normal().string();
                if (isSafeMediaRelativeId(entry) && seenEntries.insert(entry).second)
                    relativeEntries.push_back(entry);
            }
        }
    }

    if (relativeEntries.empty()) {
        if (errorMessage)
            *errorMessage = "No downloadable media found.";
        return std::nullopt;
    }

    return relativeEntries;
}

std::optional<MediaDeletionTargets> mediaSelectionDeletionTargets(const std::filesystem::path &mediaRoot,
                                                                  const std::vector<MediaSelection> &selections,
                                                                  std::string *errorMessage)
{
    MediaDeletionTargets targets;
    std::set<std::string> seenPaths;
    std::error_code ec;

    const auto addTarget = [&](const std::filesystem::path &path, bool folder) -> bool {
        if (!pathIsInsideRoot(mediaRoot, path)) {
            if (errorMessage)
                *errorMessage = "Selected media item is outside the media drive.";
            return false;
        }

        const std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
        if (ec || canonical.empty()) {
            if (errorMessage)
                *errorMessage = "Selected media item not found.";
            return false;
        }
        ec.clear();

        const std::string key = canonical.string();
        if (!seenPaths.insert(key).second)
            return true;

        if (folder)
            targets.folders.push_back(canonical);
        else
            targets.files.push_back(canonical);
        return true;
    };

    for (const MediaSelection &selection : selections) {
        if (selection.kind == "folder") {
            const auto itemPath = resolveMediaLibraryPath(mediaRoot, selection.id);
            if (!itemPath || !std::filesystem::is_directory(*itemPath, ec)) {
                if (errorMessage)
                    *errorMessage = "Selected media item not found.";
                return std::nullopt;
            }
            ec.clear();

            if (!addTarget(*itemPath, true))
                return std::nullopt;
            continue;
        }

        if (selection.kind == "image") {
            const auto imagePath = sdBackupImagePath(mediaRoot, selection.id);
            if (!imagePath) {
                if (errorMessage)
                    *errorMessage = "Selected SD image not found.";
                return std::nullopt;
            }
            if (!addTarget(*imagePath, false))
                return std::nullopt;
            continue;
        }

        if (selection.kind == "still") {
            const std::vector<std::filesystem::path> files = stillGroupFilesForId(mediaRoot, selection.id);
            if (files.empty()) {
                if (errorMessage)
                    *errorMessage = "Selected still not found.";
                return std::nullopt;
            }
            for (const auto &file : files) {
                if (!addTarget(file, false))
                    return std::nullopt;
            }
        }
    }

    if (targets.folders.empty() && targets.files.empty()) {
        if (errorMessage)
            *errorMessage = "No selected media found.";
        return std::nullopt;
    }

    return targets;
}

std::string mediaDownloadUrl(const std::string &kind, const std::string &id)
{
    return "/api/media/download?kind=" + urlEncodeComponent(kind) + "&id=" + urlEncodeComponent(id);
}

std::string mediaContentTypeForFile(const std::filesystem::path &path)
{
    const std::string ext = toLowerAsciiCopy(path.extension().string());
    if (ext == ".jpg" || ext == ".jpeg")
        return "image/jpeg";
    if (ext == ".png")
        return "image/png";
    if (ext == ".tif" || ext == ".tiff")
        return "image/tiff";
    if (ext == ".dng")
        return "image/x-adobe-dng";
    if (ext == ".wav")
        return "audio/wav";
    if (ext == ".mp4" || ext == ".m4v")
        return "video/mp4";
    if (ext == ".mov")
        return "video/quicktime";
    if (ext == ".gcsv")
        return "text/csv; charset=utf-8";
    return "application/octet-stream";
}

std::string sanitizeDownloadFileName(std::string name)
{
    name = trimAscii(name);
    if (name.empty())
        name = "Apertar-Media";
    for (char &ch : name) {
        if (ch == '"' || ch == '\\' || ch == '/' || ch == '\r' || ch == '\n' || ch == '\0')
            ch = '_';
    }
    return name;
}

bool sendFileChunk(int clientFd, const char *data, size_t size)
{
    const char *cursor = data;
    size_t remaining = size;
    while (remaining > 0) {
        const ssize_t written = ::send(clientFd, cursor, remaining, MSG_NOSIGNAL);
        if (written <= 0)
            return false;
        cursor += written;
        remaining -= static_cast<size_t>(written);
    }
    return true;
}

void streamFileToClient(int clientFd, const std::filesystem::path &path, const std::function<bool()> &stop = {})
{
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open())
        return;

    std::array<char, 64 * 1024> buffer{};
    while (input.good()) {
        if (stop && stop())      // T50: a take is starting; give the card back within one chunk
            break;
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize bytesRead = input.gcount();
        if (bytesRead <= 0)
            break;
        if (!sendFileChunk(clientFd, buffer.data(), static_cast<size_t>(bytesRead)))
            break;
    }
}

// An SD backup image as an attachment with its length (xz data: no compression on the wire).
WebServer::Response sdBackupImageResponse(const std::filesystem::path &filePath)
{
    WebServer::Response response;
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(filePath, ec);
    if (ec) {
        response.status = 404;
        response.contentType = "application/json; charset=utf-8";
        response.body = errorReply(-1, "SD image not found.");
        return response;
    }
    response.contentType = filePath.extension() == ".xz" ? "application/x-xz" : "application/octet-stream";
    response.streaming = true;
    response.headers.push_back({"Content-Disposition",
                                "attachment; filename=\"" + sanitizeDownloadFileName(filePath.filename().string()) + "\""});
    response.headers.push_back({"Content-Length", std::to_string(static_cast<uint64_t>(size))});
    response.streamWriter = [filePath](int clientFd) { streamFileToClient(clientFd, filePath, playbackYieldActive); };
    return response;
}

// T51: bytes [first, last] of a file, from a descriptor of our own (O_CLOEXEC, so a forked zip or sudo helper never
// holds it), 64 KiB at a time. The stop callback is asked between chunks (a take is starting), and what was sent is
// dropped from the page cache behind it, as the DNG writer does.
void streamFileRangeToClient(int clientFd, const std::filesystem::path &path, uint64_t first, uint64_t last,
                             const std::function<bool()> &stop = {})
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    std::array<char, 64 * 1024> buffer{};
    uint64_t position = first;
    while (position <= last) {
        if (stop && stop())
            break;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(buffer.size(), last - position + 1));
        const ssize_t got = ::pread(fd, buffer.data(), want, static_cast<off_t>(position));
        if (got <= 0)
            break;
        if (!sendFileChunk(clientFd, buffer.data(), static_cast<size_t>(got)))
            break;
        ::posix_fadvise(fd, static_cast<off_t>(position), got, POSIX_FADV_DONTNEED);
        position += static_cast<uint64_t>(got);
    }
    ::close(fd);
}

// One range of "bytes=a-b", "a-" or "-n" over a file of `size` bytes. False: several ranges or a form we do not read
// (the caller sends the whole file); `satisfiable` false: 416.
bool parseSingleByteRange(const std::string &header, uint64_t size, uint64_t *first, uint64_t *last, bool *satisfiable)
{
    *satisfiable = true;
    if (header.rfind("bytes=", 0) != 0 || header.find(',') != std::string::npos)
        return false;
    const std::string spec = header.substr(6);
    const size_t dash = spec.find('-');
    if (dash == std::string::npos)
        return false;
    const std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
    const auto digits = [](const std::string &s) { return !s.empty() && s.size() < 19 && s.find_first_not_of("0123456789") == std::string::npos; };
    if (a.empty() && digits(b)) {                       // the last n bytes
        const uint64_t n = std::stoull(b);
        if (n == 0 || size == 0) { *satisfiable = false; return true; }
        *first = n >= size ? 0 : size - n;
        *last = size - 1;
        return true;
    }
    if (!digits(a) || (!b.empty() && !digits(b)))
        return false;
    *first = std::stoull(a);
    *last = b.empty() ? size - 1 : std::min<uint64_t>(std::stoull(b), size ? size - 1 : 0);
    if (size == 0 || *first >= size || *first > *last)
        *satisfiable = false;
    return true;
}

std::string zipProgramPath()
{
    return existingExecutablePath({"/usr/bin/zip", "/bin/zip"});
}

void streamZipArchiveToClient(int clientFd,
                              const std::filesystem::path &workingDirectory,
                              const std::vector<std::string> &relativeEntries,
                              const std::function<bool()> &stop = {})
{
    const std::string zipPath = zipProgramPath();
    if (zipPath.empty() || relativeEntries.empty())
        return;

    int pipeFds[2] = {-1, -1};
    if (::pipe(pipeFds) != 0)
        return;

    const pid_t child = ::fork();
    if (child == 0) {
        ::close(pipeFds[0]);
        if (::chdir(workingDirectory.c_str()) != 0)
            _exit(126);
        if (::dup2(pipeFds[1], STDOUT_FILENO) < 0)
            _exit(126);
        ::close(pipeFds[1]);

        const int nullFd = ::open("/dev/null", O_WRONLY);
        if (nullFd >= 0) {
            ::dup2(nullFd, STDERR_FILENO);
            ::close(nullFd);
        }

        std::vector<std::string> args;
        args.reserve(relativeEntries.size() + 6);
        args.push_back(zipPath);
        args.push_back("-r");
        args.push_back("-0");
        args.push_back("-q");
        args.push_back("-");
        args.push_back("--");
        for (const auto &entry : relativeEntries)
            args.push_back(entry);

        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (std::string &arg : args)
            argv.push_back(arg.data());
        argv.push_back(nullptr);
        ::execv(zipPath.c_str(), argv.data());
        _exit(127);
    }

    ::close(pipeFds[1]);
    if (child < 0) {
        ::close(pipeFds[0]);
        return;
    }

    std::array<char, 64 * 1024> buffer{};
    bool stopped = false;
    while (true) {
        if (stop && stop()) {    // T50: a take is starting; stop the archive within one chunk
            stopped = true;
            break;
        }
        const ssize_t bytesRead = ::read(pipeFds[0], buffer.data(), buffer.size());
        if (bytesRead <= 0)
            break;
        if (!sendFileChunk(clientFd, buffer.data(), static_cast<size_t>(bytesRead)))
            break;
    }

    ::close(pipeFds[0]);
    if (stopped)
        ::kill(child, SIGTERM);
    int status = 0;
    ::waitpid(child, &status, 0);
}

// GET /api/media/clip (T47): one clip's facts, in the touch UI's words (design §4.3).
std::string clipInfoJson(const std::string &id, const std::filesystem::path &dir, const playback::ClipFacts &f, const std::string &held)
{
    std::ostringstream out;
    out << "{\"ok\":true,\"kind\":\"folder\",\"id\":\"" << escapeJson(id) << "\",\"name\":\"" << escapeJson(f.name) << "\""
        << ",\"format\":\"cdng\",\"playable\":true,\"play_reason\":\"\""
        << ",\"frame_count\":" << f.frames.count()
        << ",\"first_number\":" << f.frames.first << ",\"last_number\":" << f.frames.last
        << ",\"holes\":[";
    for (size_t i = 0; i < f.holes.size(); ++i)
        out << (i ? "," : "") << '[' << f.holes[i].first << ',' << f.holes[i].second << ']';
    out << "],\"missing_frames\":" << f.frames.missing() << ",\"empty_frames\":" << f.frames.empty
        << ",\"fps\":" << f.fps << ",\"fps_fallback\":" << (f.fpsFallback ? "true" : "false")
        << ",\"ramp\":" << (f.ramp ? "{\"present\":true}" : "null")
        << ",\"token\":\"" << f.token << "\""
        << ",\"width\":" << f.first.width << ",\"height\":" << f.first.height << ",\"bits\":" << f.first.bits
        << ",\"compression\":\"" << (f.first.compression == 7 ? "lossless" : "uncompressed") << "\""
        << ",\"companded\":" << (f.companded ? "true" : "false")
        << ",\"timecode_start\":\"" << f.timecodeStart << "\"";
    const bool hasAudio = f.hasAudio;
    std::string soundText = "None";
    if (hasAudio) {
        const auto format = wavFormatForFile(dir / (f.name + ".wav"));
        soundText = format ? wavSoundText(*format) : "WAV (unreadable)";
    } else {
        std::error_code rawEc;
        if (std::filesystem::exists(dir / "audio_capture.raw", rawEc))
            soundText = "Not finalised: audio_capture.raw is on the media (raw2wav.py makes a WAV)";
    }
    char fpsBuf[32];
    std::snprintf(fpsBuf, sizeof fpsBuf, "%.3f", f.fps);
    out << ",\"has_audio\":" << (hasAudio ? "true" : "false")
        << ",\"sound_text\":\"" << escapeJson(soundText) << "\""
        << ",\"audio_url\":\"" << (hasAudio ? escapeJson("/api/media/file?kind=folder&id=" + urlEncodeComponent(id) + "&name=" + urlEncodeComponent(f.name + ".wav")) : std::string()) << "\""
        << ",\"fps_badge\":\"" << fpsBuf << " FPS\""
        << ",\"info_line\":\"cDNG sequence \u2022 " << f.frames.count() << " frames\""
        << ",\"meta\":{\"captured\":\"" << escapeJson(f.shotDateText) << "\",\"type\":\"cDNG sequence\""
        << ",\"resolution\":\"" << f.first.width << " x " << f.first.height << "\""
        << ",\"bit_depth\":\"" << f.first.bits << "-bit\""
        << ",\"frame_rate\":\"" << fpsBuf << " fps\""
        << ",\"duration\":\"" << f.durationText << "\""
        << ",\"frames\":\"" << f.frames.count() << "\""
        << ",\"clip_size\":\"" << escapeJson(f.sizeText_) << "\""
        << ",\"path\":\"" << escapeJson(dir.string()) << "\"}"
        << ",\"extra\":{\"sound\":\"" << escapeJson(soundText) << "\""
        << ",\"format\":\"" << escapeJson(f.formatText) << "\""
        << ",\"dropped\":\"" << escapeJson(f.droppedText) << "\"}";
    if (!held.empty())
        out << ",\"held\":\"" << held << "\"";
    out << '}';
    return out.str();
}

std::vector<MediaLibraryItem> discoverMediaLibraryItems(const std::filesystem::path &mediaRoot, double fps, bool held)
{
    std::vector<MediaLibraryItem> items;
    std::error_code ec;
    if (!std::filesystem::exists(mediaRoot, ec) || !std::filesystem::is_directory(mediaRoot, ec))
        return items;
    ec.clear();

    const auto addItemStats = [](MediaLibraryItem *item, const MediaPathStats &stats) {
        if (!item)
            return;
        item->sizeBytes = stats.sizeBytes;
        item->sizeText = formatBytesHuman(stats.sizeBytes);
        item->fileCount = stats.fileCount;
        if (stats.modifiedValid) {
            item->modifiedTime = stats.modifiedTime;
            item->modifiedText = formatFileTimestampHuman(stats.modifiedTime);
            item->modifiedMs = fileTimeToUnixMilliseconds(stats.modifiedTime);
        }
    };

    for (const auto &entry : std::filesystem::directory_iterator(mediaRoot, ec)) {
        if (ec)
            break;
        if (!entry.is_directory(ec)) {
            ec.clear();
            continue;
        }

        const std::string folderName = entry.path().filename().string();
        if (folderName == "Photos" || folderName == "Audio") {
            ec.clear();
            continue;
        }

        // T47: a cDNG take answers from its own files first. The cache is keyed on the folder's time, so an
        // unchanged take costs one stat and the scan below (which opens the folder) never runs for it. In a
        // hold nothing may read the card: only what the cache already knows is listed.
        playback::ClipFacts facts;
        bool haveFacts = false;
        if (folderName.rfind("Timelapse_", 0) != 0) {
            haveFacts = held ? clipFactsCache().peek(entry.path(), facts) : ((facts = clipFactsCache().get(entry.path())).ok);
            haveFacts = haveFacts && facts.ok;
        }
        if (held && !haveFacts) {
            ec.clear();
            continue;
        }

        bool containsMediaFrame = haveFacts;
        std::string containerType;
        if (!haveFacts) {
            std::error_code scanEc;
            for (const auto &child : std::filesystem::recursive_directory_iterator(
                     entry.path(), std::filesystem::directory_options::skip_permission_denied, scanEc)) {
                if (scanEc)
                    break;
                if (child.is_regular_file(scanEc)) {
                    if (hasStillImageExtension(child.path()))
                        containsMediaFrame = true;
                    if (hasClipContainerExtension(child.path()))
                        containerType = clipContainerTypeLabel(child.path());
                }
                if (containsMediaFrame || !containerType.empty())
                    break;
                scanEc.clear();
            }
        }
        if (!containsMediaFrame && containerType.empty()) {
            ec.clear();
            continue;
        }

        MediaLibraryItem item;
        item.id = folderName;
        item.kind = "folder";
        item.category = folderName.rfind("Timelapse_", 0) == 0 ? "timelapse" : "clip";
        item.name = folderName;
        item.type = item.category == "timelapse"
            ? "Timelapse"
            : (!containerType.empty() ? containerType : "cDNG Clip");
        // A cDNG take answers from its own files (T47): its FPS, its span, its holes, its timecode. The
        // cache is keyed on the folder's time, so an unchanged take costs one stat. In a hold nothing may
        // read the card: the last cached answer, or the bare entry.
        if (haveFacts) {
            item.sizeBytes = facts.bytes;
            item.sizeText = facts.sizeText_;
            item.fileCount = facts.frames.count();
            item.frameCount = facts.frames.count();
            item.durationText = facts.durationText;
            item.fpsText = facts.fpsText;
            std::error_code timeEc;
            const auto folderTime = std::filesystem::last_write_time(entry.path(), timeEc);
            if (!timeEc) {
                item.modifiedTime = folderTime;
                item.modifiedText = formatFileTimestampHuman(folderTime);
                item.modifiedMs = fileTimeToUnixMilliseconds(folderTime);
            }
            item.format = "cdng";
            item.formatLabel = "cDNG clip";
            item.playable = true;
            item.fps = facts.fps;
            item.fpsFallback = facts.fpsFallback;
            item.shotDateText = facts.shotDateText;
            item.shotMs = facts.shotMs;
            item.firstNumber = facts.frames.first;
            item.lastNumber = facts.frames.last;
            item.missingFrames = facts.frames.missing();
            item.emptyFrames = facts.frames.empty;
            item.ramp = facts.ramp;
            item.token = facts.token;
            item.timecodeStart = facts.timecodeStart;
            item.hasAudio = facts.hasAudio;
        } else if (!held) {
            const MediaPathStats stats = mediaStatsForPath(entry.path());
            addItemStats(&item, stats);
            item.frameCount = stats.frameCount;
            item.durationText = !containerType.empty()
                ? "--"
                : durationTextForFrameCount(stats.frameCount, fps);
            item.fpsText = compactNumber(fps) + " FPS";
        }
        item.downloadUrl = mediaDownloadUrl(item.kind, item.id);
        items.push_back(std::move(item));
        ec.clear();
    }

    const std::filesystem::path photosDir = mediaRoot / "Photos";
    if (std::filesystem::exists(photosDir, ec) && std::filesystem::is_directory(photosDir, ec)) {
        std::map<std::string, std::vector<std::filesystem::path>> stillGroups;
        std::map<std::string, std::string> displayStems;
        for (const auto &entry : std::filesystem::directory_iterator(photosDir, ec)) {
            if (ec)
                break;
            if (!entry.is_regular_file(ec) || !hasStillImageExtension(entry.path())) {
                ec.clear();
                continue;
            }
            const std::string stem = entry.path().stem().string();
            const std::string key = toLowerAsciiCopy(stem);
            stillGroups[key].push_back(entry.path());
            displayStems.emplace(key, stem);
            ec.clear();
        }

        for (auto &[key, files] : stillGroups) {
            std::sort(files.begin(), files.end(), [](const auto &lhs, const auto &rhs) {
                return lhs.filename().string() < rhs.filename().string();
            });

            MediaLibraryItem item;
            item.id = "Photos/" + displayStems[key];
            item.kind = "still";
            item.category = "still";
            item.type = stillTypeLabelForFiles(files);
            item.name = displayStems[key];
            const MediaPathStats stats = mediaStatsForFileList(files);
            addItemStats(&item, stats);
            item.frameCount = 1;
            item.durationText = "Still";
            item.fpsText = compactNumber(fps) + " FPS";
            item.downloadUrl = mediaDownloadUrl(item.kind, item.id);
            items.push_back(std::move(item));
        }
    }

    const std::filesystem::path audioDir = mediaRoot / "Audio";
    if (std::filesystem::exists(audioDir, ec) && std::filesystem::is_directory(audioDir, ec)) {
        for (const auto &entry : std::filesystem::directory_iterator(audioDir, ec)) {
            if (ec)
                break;
            if (!entry.is_directory(ec)) {
                ec.clear();
                continue;
            }

            bool containsWav = false;
            std::error_code scanEc;
            for (const auto &child : std::filesystem::directory_iterator(entry.path(), scanEc)) {
                if (scanEc)
                    break;
                if (child.is_regular_file(scanEc) && hasAudioExtension(child.path())) {
                    containsWav = true;
                    break;
                }
                scanEc.clear();
            }
            if (!containsWav) {
                ec.clear();
                continue;
            }

            const std::string folderName = entry.path().filename().string();
            MediaLibraryItem item;
            item.id = "Audio/" + folderName;
            item.kind = "folder";
            item.category = "audio";
            item.type = "WAV Audio";
            item.name = folderName;
            const MediaPathStats stats = mediaStatsForPath(entry.path());
            addItemStats(&item, stats);
            item.frameCount = 0;
            item.durationText = wavDurationTextForFolder(entry.path());
            item.fpsText = "Audio";
            item.downloadUrl = mediaDownloadUrl(item.kind, item.id);
            items.push_back(std::move(item));
            ec.clear();
        }
    }

    // SD backup images in the media root (a directory listing; skipped in a hold, like the other card reads).
    if (!held) {
        for (const auto &[imageName, imageSize] : listSdBackupImages(mediaRoot)) {
            MediaLibraryItem item;
            item.id = imageName;
            item.kind = "image";
            item.category = "image";
            item.type = "SD image";
            item.name = imageName;
            item.sizeBytes = imageSize;
            item.sizeText = formatBytesHuman(imageSize);
            item.fileCount = 1;
            item.durationText = "--";
            item.fpsText = "--";
            std::error_code timeEc;
            const auto imageTime = std::filesystem::last_write_time(mediaRoot / imageName, timeEc);
            if (!timeEc) {
                item.modifiedTime = imageTime;
                item.modifiedText = formatFileTimestampHuman(imageTime);
                item.modifiedMs = fileTimeToUnixMilliseconds(imageTime);
            }
            item.downloadUrl = mediaDownloadUrl(item.kind, item.id);
            items.push_back(std::move(item));
        }
    }

    std::sort(items.begin(), items.end(), [](const MediaLibraryItem &lhs, const MediaLibraryItem &rhs) {
        if (lhs.modifiedTime != rhs.modifiedTime)
            return lhs.modifiedTime > rhs.modifiedTime;
        return lhs.name > rhs.name;
    });
    return items;
}

std::optional<std::filesystem::path> findPresetFileByName(const std::string &fileName)
{
    if (!isSafePresetFileName(fileName))
        return std::nullopt;

    std::error_code ec;
    for (const auto &directory : presetDirectoryCandidates()) {
        const auto path = directory / fileName;
        if (std::filesystem::exists(path, ec) && std::filesystem::is_regular_file(path, ec))
            return path;
        ec.clear();
    }

    return std::nullopt;
}

bool importPresetFileToCamera(const std::string &uploadedFileName,
                              const std::string &payload,
                              std::string *importedName,
                              bool *alreadyExists,
                              std::string *errorMessage)
{
    const std::string trimmedPayload = trimAscii(payload);
    if (trimmedPayload.empty() || trimmedPayload.front() != '{' || trimmedPayload.back() != '}') {
        if (errorMessage)
            *errorMessage = "The uploaded preset file is not valid JSON.";
        return false;
    }

    std::string resolvedName;
    if (const auto parsedName = extractJsonStringField(payload, "name")) {
        resolvedName = sanitizePresetFileStem(*parsedName);
    } else {
        resolvedName = sanitizePresetFileStem(stripPresetFileSuffix(uploadedFileName));
    }

    const auto existing = discoverPresetFiles();
    const std::string normalizedResolvedName = toLowerAsciiCopy(resolvedName);
    for (const auto &preset : existing) {
        if (toLowerAsciiCopy(preset.displayName) == normalizedResolvedName) {
            if (importedName)
                *importedName = preset.displayName;
            if (alreadyExists)
                *alreadyExists = true;
            return true;
        }
    }

    const std::filesystem::path directory = preferredPresetDirectory();
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        if (errorMessage)
            *errorMessage = "Could not create the preset folder on the camera.";
        return false;
    }

    const std::string fileName = sanitizePresetFileStem(resolvedName) + ".apertar-preset.json";
    const std::filesystem::path finalPath = directory / fileName;
    if (!settingsFile::atomicWrite(finalPath, payload)) {
        if (errorMessage)
            *errorMessage = "Could not save the uploaded preset on the camera.";
        return false;
    }

    if (importedName)
        *importedName = resolvedName;
    if (alreadyExists)
        *alreadyExists = false;
    return true;
}

std::string buildCurrentPresetPayload(const std::string &presetName, const CaptureSettings &settings)
{
    const SharedUiSettingsSnapshot uiSnapshot = readSharedUiSettings();
    const std::map<std::string, std::string> uiValues = readSharedUiGeneralSettingsMap();

    std::ostringstream out;
    out << "{";
    out << "\"type\":\"apertar-preset\""
        << ",\"version\":1"
        << ",\"name\":\"" << escapeJson(trimAscii(presetName)) << "\""
        << ",\"createdAt\":\"" << escapeJson(currentUtcIsoTimestamp()) << "\""
        << ",\"settings\":{";

    bool firstSetting = true;
    auto addComma = [&]() {
        if (!firstSetting)
            out << ',';
        firstSetting = false;
    };
    auto addBool = [&](const char *key, bool value) {
        addComma();
        out << '"' << key << "\":" << (value ? "true" : "false");
    };
    auto addNumberString = [&](const char *key, const std::string &value) {
        addComma();
        out << '"' << key << "\":" << value;
    };
    auto addString = [&](const char *key, const std::string &value) {
        addComma();
        out << '"' << key << "\":\"" << escapeJson(value) << '"';
    };
    auto addBoolFromMap = [&](const char *key, bool fallback) {
        const auto it = uiValues.find(key);
        addBool(key, it != uiValues.end() ? parseUiSettingsBool(it->second, fallback) : fallback);
    };
    auto addDoubleFromMap = [&](const char *key) {
        const auto it = uiValues.find(key);
        if (it == uiValues.end())
            return;
        if (const auto parsed = parseDoubleValue(it->second))
            addNumberString(key, compactNumber(*parsed));
    };
    auto addIntFromMap = [&](const char *key) {
        const auto it = uiValues.find(key);
        if (it == uiValues.end())
            return;
        if (const auto parsed = parseIntegerValue(it->second))
            addNumberString(key, std::to_string(*parsed));
    };
    auto addStringFromMap = [&](const char *key) {
        const auto it = uiValues.find(key);
        if (it == uiValues.end())
            return;
        addString(key, it->second);
    };

    addBoolFromMap("zebraEnabled", uiSnapshot.zebraEnabled);
    addDoubleFromMap("zebraThreshold");
    addBoolFromMap("focusPeakingEnabled", uiSnapshot.focusPeakingEnabled);
    addDoubleFromMap("focusPeakingThreshold");
    addStringFromMap("focusPeakingColor");
    addBoolFromMap("grayscaleEnabled", uiSnapshot.grayscaleEnabled);
    addBoolFromMap("smpteEnabled", uiSnapshot.smpteEnabled);
    addBoolFromMap("anamorphicDesqueezeEnabled", false);
    addStringFromMap("anamorphicRatio");
    addBoolFromMap("falseColorEnabled", uiSnapshot.falseColorEnabled);
    addIntFromMap("falseColorMode");
    addBoolFromMap("guidesEnabled", uiSnapshot.guidesEnabled);
    addStringFromMap("guidesType");
    addIntFromMap("guidesThickness");
    addBoolFromMap("centerMarkerEnabled", uiSnapshot.centerMarkerEnabled);
    addStringFromMap("centerMarkerType");
    addString("uiOrientation",
              uiValues.count("uiOrientation")
                  ? normalizeUiOrientationValue(uiValues.at("uiOrientation"))
                  : uiSnapshot.uiOrientation);
    if (const auto it = uiValues.find("cameraControlsOpacity"); it != uiValues.end()) {
        if (const auto parsed = parseDoubleValue(it->second))
            addNumberString("cameraControlsOpacity", compactNumber(std::clamp(*parsed, 0.15, 1.0)));
        else
            addNumberString("cameraControlsOpacity", compactNumber(uiSnapshot.cameraControlsOpacity));
    } else {
        addNumberString("cameraControlsOpacity", compactNumber(uiSnapshot.cameraControlsOpacity));
    }
    addString("cameraControlsMode",
              uiValues.count("cameraControlsMode")
                  ? normalizeCameraControlsModeValue(uiValues.at("cameraControlsMode"))
                  : uiSnapshot.cameraControlsMode);
    addBoolFromMap("dateTimeOverlayEnabled", uiSnapshot.dateTimeOverlayEnabled);
    addBoolFromMap("recordingFrameEnabled", uiSnapshot.recordingFrameEnabled);
    addBoolFromMap("frameBufferBarEnabled", uiSnapshot.frameBufferBarEnabled);
    addBoolFromMap("recordingRedTimecodeEnabled", uiSnapshot.recordingRedTimecodeEnabled);
    addBoolFromMap("audioRecordedOutlineEnabled", uiSnapshot.audioRecordedOutlineEnabled);
    addBoolFromMap("externalMonitorEnabled", false);
    if (const auto it = uiValues.find("externalMonitorMode"); it != uiValues.end())
        addString("externalMonitorMode", it->second);
    if (const auto it = uiValues.find("recordCameras"); it != uiValues.end())
        addString("recordCameras", apertar::dualsettings::normalizeRecordCameras(it->second));
    if (const auto it = uiValues.find("externalMonitorInfoOverlay"); it != uiValues.end())
        addString("externalMonitorInfoOverlay", it->second);
    if (const auto it = uiValues.find("externalMonitorOrientation"); it != uiValues.end())
        addString("externalMonitorOrientation", normalizeExternalMonitorOrientationValue(it->second));
    addBoolFromMap("lutPreviewEnabled", uiSnapshot.lutPreviewEnabled);
    addStringFromMap("lutPreviewFile");
    addBoolFromMap("horizontalLevelEnabled", false);
    addStringFromMap("horizontalLevelColor");
    addString("timecodeMode",
              uiValues.count("timecodeMode")
                  ? normalizeTimecodeModeValue(uiValues.at("timecodeMode"))
                  : uiSnapshot.timecodeMode);
    addBoolFromMap("fileTimecodeSeparate", uiSnapshot.fileTimecodeSeparate);
    addBoolFromMap("photoModeEnabled", false);
    addBoolFromMap("photoLongExposureEnabled", uiSnapshot.photoLongExposureEnabled);
    addBoolFromMap("photoBracketingEnabled", uiSnapshot.photoBracketingEnabled);
    addNumberString("photoBracketingEv", compactNumber(settings.bracketingEv));
    addStringFromMap("photoTimer");
    addStringFromMap("photoBurst");
    addString("photoFormat",
              uiValues.count("photoFormat")
                  ? normalizePhotoFormatValue(uiValues.at("photoFormat"))
                  : uiSnapshot.photoFormat);
    addString("photoTimelapse",
              uiValues.count("photoTimelapse")
                  ? normalizePhotoTimelapseValue(uiValues.at("photoTimelapse"))
                  : uiSnapshot.photoTimelapse);
    addBoolFromMap("soundRecorderEnabled", false);
    addBoolFromMap("recordAudioEnabled", true);
    addBoolFromMap("recordGyroEnabled", false);
    addBoolFromMap("liveAudioMonitoringEnabled", false);
    addBoolFromMap("audioMeterEnabled", false);
    addStringFromMap("audioInputDevice");
    addStringFromMap("audioOutputDevice");
    addString("audioSampleFormat", uiSnapshot.audioSampleFormat);
    addNumberString("audioSampleRate", std::to_string(uiSnapshot.audioSampleRate));
    addString("audioChannels", uiSnapshot.audioChannels);
    addIntFromMap("inputVolume");
    addIntFromMap("headphoneVolume");
    addStringFromMap("batteryType");
    addStringFromMap("batteryCapacity");
    addIntFromMap("customBatteryWh");
    addDoubleFromMap("customBatteryFullVoltage");
    addDoubleFromMap("customBatteryEmptyVoltage");
    addStringFromMap("sleepMode");
    addIntFromMap("standbyTimeoutSeconds");
    addBoolFromMap("standbyUsbPowerOff", false);

    const bool photoModeEnabled =
        uiValues.count("photoModeEnabled") ? parseUiSettingsBool(uiValues.at("photoModeEnabled"), false) : false;
    addString("cameraFps", formatPresetFps(settings.fps));
    addString("cameraIso", settings.isoAuto ? "Auto" : formatPresetIso(settings.iso));
    addBool("cameraFpsSpeedRamp", settings.fpsSpeedRamp);
    addString("cameraFpsSpeedRampShutter", settings.fpsSpeedRampKeepExposure ? "exposure" : "angle");
    addString("cameraFpsSpeedRampAudio", settings.fpsSpeedRampStretchAudio ? "stretch" : "real");
    addString("cameraFpsSpeedRampAfter", settings.fpsSpeedRampReturn ? "return" : "stay");
    addString("cameraClipNameTemplate", settings.clipNameTemplate);
    addBool("cameraFpsPhaseLock", settings.fpsPhaseLock);
    addString("cameraTimecodeMode", toString(settings.timecodeMode));
    addNumberString("cameraConformFps", jsonNumber(settings.conformFps, 3));
    addBool("cameraClearHdr", settings.clearHdr);
    addNumberString("cameraHdrThresholdHigh", std::to_string(settings.hdrThresholdHigh));
    addNumberString("cameraHdrThresholdLow", std::to_string(settings.hdrThresholdLow));
    addNumberString("cameraHdrBlend", std::to_string(settings.hdrBlend));
    addNumberString("cameraHdrGainAdder", std::to_string(settings.hdrGainAdder));
    addNumberString("cameraExposureCompensation", compactNumber(settings.exposureCompensation));
    addString("cameraExposureMetering", settings.exposureMetering);
    addString("cameraShutterMode", photoModeEnabled ? "speed" : "angle");
    addString("cameraShutterAngle", formatPresetShutterAngle(settings.shutterUs, settings.fps, settings.shutterAuto));
    addString("cameraShutterSpeed", formatPresetShutterSpeed(settings.shutterUs, settings.shutterAuto));
    addString("cameraWhiteBalance", formatPresetWhiteBalance(settings.whiteBalanceKelvin, settings.whiteBalanceAuto));
    addString("cameraResolution", formatPresetResolution(settings.resolution.width, settings.resolution.height));
    addNumberString("cameraResolutionWidth", std::to_string(settings.resolution.width));
    addNumberString("cameraResolutionHeight", std::to_string(settings.resolution.height));
    addString("cameraRecordingFormat", toString(settings.recordingFormat));
    addString("cameraCdngCompression", toString(settings.cdngCompression));
    addString("cameraCdngLog", toString(settings.cdngLog));
    addString("cameraLossyDngRatio", toWireValue(settings.lossyDngRatio));
    addString("cameraProresProfile", toString(settings.proresProfile));
    addString("cameraProresColorProfile", toString(settings.proresColorProfile));
    addString("cameraCdngPreviewColorProfile", toString(settings.cdngPreviewColorProfile));
    addString("cameraTuningFile", settings.tuningFile);
    addString("cameraH264Resolution", settings.h264Resolution.width > 0 && settings.h264Resolution.height > 0
        ? settings.h264Resolution.toString() : "Match Capture");
    addString("cameraRawBitDepth", formatRawBitDepthValue(settings.rawBitDepth));
    addString("cameraAutofocusMode", toString(settings.autofocusMode));
    addString("cameraAutofocusRange", toString(settings.autofocusRange));
    addString("cameraAutofocusSpeed", toString(settings.autofocusSpeed));
    addNumberString("cameraAutofocusWindowX", jsonNumber(settings.autofocusWindowX, 3));
    addNumberString("cameraAutofocusWindowY", jsonNumber(settings.autofocusWindowY, 3));
    addNumberString("cameraAutofocusWindowWidth", jsonNumber(settings.autofocusWindowWidth, 3));
    addNumberString("cameraAutofocusWindowHeight", jsonNumber(settings.autofocusWindowHeight, 3));
    for (const char *key : {"monitoringOrder", "recordOrder", "audioOrder", "powerOrder", "systemOrder",
                           "wifiOrder", "infoOrder", "sidebarOrder", "favoritesOrder"})
        addStringFromMap(key);

    out << "}}";
    return out.str();
}

bool saveCurrentPresetToCamera(const std::string &requestedName,
                               const CaptureSettings &settings,
                               std::string *savedName,
                               std::string *savedFileName,
                               bool *overwritten,
                               std::string *errorMessage)
{
    const std::string trimmedName = trimAscii(requestedName);
    if (trimmedName.empty()) {
        if (errorMessage)
            *errorMessage = "Preset name cannot be empty.";
        return false;
    }

    const std::string normalizedRequestedName = toLowerAsciiCopy(trimmedName);
    std::filesystem::path finalPath;
    std::string fileName;
    bool replacingExisting = false;
    for (const auto &preset : discoverPresetFiles()) {
        if (toLowerAsciiCopy(preset.displayName) == normalizedRequestedName) {
            finalPath = preset.path;
            fileName = preset.fileName;
            replacingExisting = true;
            break;
        }
    }

    if (finalPath.empty()) {
        const std::filesystem::path directory = preferredPresetDirectory();
        std::error_code ec;
        std::filesystem::create_directories(directory, ec);
        if (ec) {
            if (errorMessage)
                *errorMessage = "Could not create the preset folder on the camera.";
            return false;
        }

        fileName = sanitizePresetFileStem(trimmedName) + ".apertar-preset.json";
        finalPath = directory / fileName;
    }

    if (!settingsFile::atomicWrite(finalPath, buildCurrentPresetPayload(trimmedName, settings))) {
        if (errorMessage)
            *errorMessage = "Could not save the preset on the camera.";
        return false;
    }

    if (savedName)
        *savedName = trimmedName;
    if (savedFileName)
        *savedFileName = fileName;
    if (overwritten)
        *overwritten = replacingExisting;
    return true;
}

bool deletePresetFileFromCamera(const std::string &fileName,
                                std::string *deletedName,
                                std::string *errorMessage)
{
    const auto presetPath = findPresetFileByName(fileName);
    if (!presetPath) {
        if (errorMessage)
            *errorMessage = "Preset not found.";
        return false;
    }

    const std::string displayName = presetDisplayNameForFile(*presetPath);
    std::error_code ec;
    if (!std::filesystem::remove(*presetPath, ec) || ec) {
        if (errorMessage)
            *errorMessage = "Could not delete the preset from the camera.";
        return false;
    }

    if (deletedName)
        *deletedName = displayName;
    return true;
}

} // namespace

ApertarCoreApp::ApertarCoreApp(Options options)
    : options_(std::move(options))
    , camera_(
          [this](const std::string &eventJson) { publishEvent(eventJson); },
          [this](PreviewFrameDescriptor frame) { enqueuePreviewFrame(std::move(frame)); })
    , gpioInput_([this](const std::string &action) { return handleHardwareInputAction(action); },
                 [this](const std::string &action) { handleHardwareInputAction(action, false); })
    , standbyPowerButton_([this](bool doublePress) { return handlePowerButtonPress(doublePress); })
    , groveAnalogInput_([this](const GroveAnalogInput::AnalogEvent &event) { handleHardwareAnalogInput(event); })
    , neoRotary4Input_([this](const std::string &action) { return handleHardwareInputAction(action); },
                       [this](const std::string &action) { handleHardwareInputAction(action, false); })
    , pcf8574Input_([this](const std::string &action) { return handleHardwareInputAction(action); })
{
    // The write queue's safety stop (see runBufferSafetyStop): lock-free, runs under the queue's mutex. Set before any take.
    bufferbudget::safetyStopHook() = [this](const bufferbudget::SafetyStopHit &hit) {
        bufferSafetyStopUsed_.store(hit.used, std::memory_order_relaxed);
        bufferSafetyStopCapacity_.store(hit.capacity, std::memory_order_relaxed);
        bufferSafetyStopRam_.store(hit.ram, std::memory_order_relaxed);
        bufferSafetyStopPending_.store(true, std::memory_order_release);
        bufferSafetyStopCv_.notify_one();
    };
    // Stop on Dropped Frame (see runBufferSafetyStop): the first drop of a take, from the writer or copy thread. Only flags.
    camera_.setDroppedFrameHook([this] {
        if (!stopOnDroppedFrameSetting_.load(std::memory_order_acquire))
            return;
        droppedFrameStopPending_.store(true, std::memory_order_release);
        bufferSafetyStopCv_.notify_one();
    });
}

ApertarCoreApp::~ApertarCoreApp()
{
    stop();
}

namespace {
// The Dual sensor switch (UI.conf dualSensorEnabled) as the relay thread reads it once a second: the file is parsed
// again only when its size or modification time changed, so an idle rig costs one stat() a second.
bool dualSensorSwitchOn()
{
    static std::mutex mutex;
    static std::filesystem::file_time_type seenTime{};
    static std::uintmax_t seenSize = static_cast<std::uintmax_t>(-1);
    static bool value = false;
    std::error_code error;
    const std::filesystem::path path = sharedUiSettingsPath();
    const auto time = std::filesystem::last_write_time(path, error);
    const std::uintmax_t size = error ? 0 : std::filesystem::file_size(path, error);
    std::lock_guard<std::mutex> lock(mutex);
    if (error) {
        seenSize = static_cast<std::uintmax_t>(-1);
        return value = false;
    }
    if (time != seenTime || size != seenSize) {
        seenTime = time;
        seenSize = size;
        value = readSharedUiSettings().dualSensorEnabled;
    }
    return value;
}
// UI.conf cam1Settings as the relay thread reads it once a second (amendment A2), re-parsed only when the file changed.
commandclasses::Ties cam1TiesCached()
{
    static std::mutex mutex;
    static std::filesystem::file_time_type seenTime{};
    static std::uintmax_t seenSize = static_cast<std::uintmax_t>(-1);
    static commandclasses::Ties value;
    std::error_code error;
    const std::filesystem::path path = sharedUiSettingsPath();
    const auto time = std::filesystem::last_write_time(path, error);
    const std::uintmax_t size = error ? 0 : std::filesystem::file_size(path, error);
    std::lock_guard<std::mutex> lock(mutex);
    if (error) {
        seenSize = static_cast<std::uintmax_t>(-1);
        return value = commandclasses::Ties{};
    }
    if (time != seenTime || size != seenSize) {
        seenTime = time;
        seenSize = size;
        value = commandclasses::parseTies(readSharedUiSettings().cam1Settings);
    }
    return value;
}
} // namespace

bool ApertarCoreApp::secondaryRole() const
{
    return cameraport::isSecondary(options_.camera);
}

// The relay (design 4.1). Primary role only; the secondary never links to anything. It runs before the media trim and
// watcher threads, so a restarted primary knows about a cam1 take before it touches the card (3.4).
void ApertarCoreApp::startCam1Client()
{
    if (secondaryRole())
        return;
    ControlClient::Options options;
    options.socketPath = kCam1SocketPath;
    options.ownSocketPath = options_.socketPath;
    options.switchOn = [] { return dualSensorSwitchOn(); };
    options.configNames = [](const std::string &port) { return cameraport::configNamesPort({}, port); };
    options.sensorPresent = [] {
        const cameraport::Node node = cameraport::resolve({}, "cam1");
        return node.valid && cameraport::sensorSubdevUnder({}, node.path);
    };
    // One sensor (either port) or none: no cam1, as the cam1 unit's ExecCondition skips it.
    options.dualSensors = [] { return cameraport::dualSensorsPresent({}, "cam1", 0, 0, nullptr); };
    options.primaryInStandby = [this] { return primaryStandby_.load(std::memory_order_acquire); };
    options.ties = [] { return cam1TiesCached(); };
    options.primaryView = [this] { return relayView(); };
    options.primaryIdle = [this] { return primaryIdleForRelay(); };
    options.primaryTakeActive = [this] { return primaryTakeActiveForRelay(); };
    options.primaryTakeStarting = [this] { return primaryTakeStarting_.load(std::memory_order_acquire); };
    options.primaryFrames = [this] { return primaryFramesForRelay(); };
    options.frameRate = [this] {
        const auto fps = jsonkeys::numberOf(relayView().settings, "fps");
        const auto rate = recordingFrameRate(fps.value_or(25.0));
        return std::pair<int64_t, int64_t>{rate.first, rate.second};
    };
    options.primaryLocked = [this] { return relayPrimaryLocked_.load(std::memory_order_acquire); };
    options.onTakeChange = [this] { onCam1TakeChange(); };
    cam1Client_.start(std::move(options));
}

// True while cam1's take or its writes may still be using the card, or cam1 is not known yet: the trim and the clip
// merge wait (design 3.4, 4.3 Writes pending). False at once, with no lock, when there is no cam1.
bool ApertarCoreApp::cam1HoldsMedium() const
{
    if (cam1Client_.unknown())
        return true;
    if (!cam1Client_.configured())
        return false;
    const ControlClient::Snapshot cam1 = cam1Client_.snapshot();
    return cam1.recording || cam1.writing;
}

// ---- the relay's view of the primary (design 4.1 Locks, 4.4) ---------------------------------------------------------------
// Runs on the command thread under commandMutex_ (or in start()). The relay thread reads the copies and the flags; it takes
// neither commandMutex_ nor the controller's mutex_.

bool ApertarCoreApp::primaryIdleForRelay() const
{
    return !camera_.rawTakeActive() && !storagepreroll::prerollActive() && !relayRecording_.load(std::memory_order_acquire) &&
           !relayTimelapse_.load(std::memory_order_acquire) && !relayStillExposure_.load(std::memory_order_acquire) &&
           !relayMediaWrites_.load(std::memory_order_acquire) && !relayPhotoMode_.load(std::memory_order_acquire) &&
           !primaryTakeStarting_.load(std::memory_order_acquire);
}

bool ApertarCoreApp::primaryTakeActiveForRelay() const
{
    return camera_.rawTakeActive() || storagepreroll::prerollActive() || relayRecording_.load(std::memory_order_acquire);
}

void ApertarCoreApp::noteRelayFrame(int64_t timestampUs)
{
    const int64_t atMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const uint32_t slot = relayFrameHead_.load(std::memory_order_relaxed) % kRelayFrameRing;
    relayFrameUs_[slot].store(timestampUs, std::memory_order_relaxed);
    relayFrameAtMs_[slot].store(atMs, std::memory_order_relaxed);
    relayFrameHead_.fetch_add(1, std::memory_order_release);   // one writer: the preview publisher
}

std::vector<skew::Stamp> ApertarCoreApp::primaryFramesForRelay() const
{
    std::vector<skew::Stamp> frames;
    const uint32_t head = relayFrameHead_.load(std::memory_order_acquire);
    const uint32_t count = std::min<uint32_t>(head, static_cast<uint32_t>(kRelayFrameRing));
    frames.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t slot = (head - 1 - i) % kRelayFrameRing;
        frames.push_back({relayFrameUs_[slot].load(std::memory_order_relaxed), relayFrameAtMs_[slot].load(std::memory_order_relaxed)});
    }
    return frames;
}

resync::PrimaryView ApertarCoreApp::relayView() const
{
    std::lock_guard<std::mutex> lock(relayViewMutex_);
    return relayView_;
}

// The controller's events keep the flags that change without a command (a write finishing, a take ending on its own).
void ApertarCoreApp::noteRelayEvent(const std::string &eventJson)
{
    const bool on = eventJson.find("\"active\":true") != std::string::npos;
    if (eventJson.find("\"event\":\"recording\"") != std::string::npos)
        relayRecording_.store(on, std::memory_order_release);
    else if (eventJson.find("\"event\":\"media_write_state\"") != std::string::npos)
        relayMediaWrites_.store(eventJson.find("\"media_writes_pending\":true") != std::string::npos, std::memory_order_release);
    else if (eventJson.find("\"event\":\"still_exposure\"") != std::string::npos)
        relayStillExposure_.store(eventJson.find("\"still_exposure_active\":true") != std::string::npos, std::memory_order_release);
}

// After each command: the primary's settingsBody (what the compare reads), the take flags, and, after the commands that can
// change what a resync sends (a "both" command, record_stop, the tie and switch settings), the preset of the same
// settings and the ladder definition.
void ApertarCoreApp::publishRelayView(const std::string &afterCommand)
{
    if (secondaryRole())
        return;
    const CaptureSettings settings = camera_.settings();
    relayRecording_.store(camera_.isRecording(), std::memory_order_release);
    relayTimelapse_.store(camera_.timelapseActive(), std::memory_order_release);
    relayPhotoMode_.store(settings.photoModeEnabled, std::memory_order_release);
    relayMediaWrites_.store(camera_.mediaWritesPending(), std::memory_order_release);
    relayPrimaryLocked_.store(camera_.phaseLockStatus().locked, std::memory_order_release);
    std::string body = "{" + settingsBody(settings) + "}";

    bool rebuild;
    {
        std::lock_guard<std::mutex> lock(relayViewMutex_);
        rebuild = !relayView_.valid || commandclasses::classOf(afterCommand) == commandclasses::Class::Both ||
                  afterCommand == "record_stop" || afterCommand == "set_cam1_settings" || afterCommand == "set_dual_sensor_enabled";
    }
    resync::Fields preset;
    std::string ladderJson;
    if (rebuild) {
        preset = resync::flattenPreset(buildCurrentPresetPayload("relay", settings));
        ladderJson = camera_.modeLadderJson();
    }
    std::lock_guard<std::mutex> lock(relayViewMutex_);
    relayView_.valid = true;
    relayView_.settings = std::move(body);
    relayView_.sensor = camera_.sensorName();
    if (rebuild) {
        relayView_.preset = std::move(preset);
        const auto text = jsonkeys::stringOf(ladderJson, "resolutions_text");
        relayView_.ladderKnown = text.has_value();
        relayView_.ladderResolutions = text.value_or("");
        relayView_.ladderEnabled = jsonkeys::boolOf(ladderJson, "enabled").value_or(false);
    }
}

bool ApertarCoreApp::start()
{
    if (running_.exchange(true))
        return true;

    shutdownRequested_ = false;
    // The secondary's role gate (design 3.3): the machine-wide standby steps, the inputs, the controls worker, UI.conf
    // writes and the audio and gyro of a take are the primary's alone.
    if (secondaryRole()) {
        uiConfWritesBlocked().store(true, std::memory_order_relaxed);
        std::cerr << "ApertarCore role secondary: standby restores off, inputs off, audio off, idle standby off, "
                     "photo mode off, UI.conf writes off\n";
    }
    if (!options_.simulateCamera && !secondaryRole() && std::filesystem::exists("/run/apertar-standby-low-power/settings")) {
        const auto result = standbyLowPower("restore");
        if (result.exitCode != 0) {
            std::cerr << "Apertar low-power startup recovery failed: " << result.output << '\n';
            running_ = false;
            return false;
        }
    }
    if (!options_.simulateCamera && !secondaryRole() && std::filesystem::exists("/run/apertar-standby-usb/ports")) {
        const auto result = standbyUsbPower("on");
        if (result.exitCode != 0)
            std::cerr << "Apertar standby USB recovery: " << result.output << '\n';
    }

    // No hardware file at any path the readers try, and no record that one existed: write the template, as the 1.6.0
    // touch UI did at its first start. A file moved away leaves a record, so it is offered for restore, not replaced.
    bool wroteDefault = false;
    {
        hardware::HardwareConfigStore &store = hardware::configStore();
        const std::filesystem::path notes = hardware::HardwareConfigStore::defaultNotesDirectory();
        std::error_code error;
        bool known = std::filesystem::exists(notes / "hardware-last-written.conf", error);
        for (const auto &path : hardwareConfigCandidatePaths())
            known = known || std::filesystem::is_regular_file(path, error);
        for (const auto &entry : std::filesystem::directory_iterator(notes / "hardware-history", error))
            known = known || entry.path().filename().string().rfind("adopted-", 0) == 0;
        if (!known) {
            const hardware::StoreResult result =
                store.replace(std::string(hwconf::kAbsentRevision), defaultHardwareConfigTemplate(), "core");
            wroteDefault = result.written;
            if (wroteDefault)
                std::cerr << "ApertarCore controls: wrote the default " << hardwareConfigDisplayPath(store.path()) << "\n";
            else
                std::cerr << "ApertarCore controls: could not write the default " << hardwareConfigDisplayPath(store.path())
                          << ": " << result.error << "\n";
        }
    }

    {
        std::lock_guard<std::mutex> lock(previewMutex_);
        previewPublisherRunning_ = true;
    }
    previewThread_ = std::thread(&ApertarCoreApp::runPreviewPublisher, this);
    startCam1Client();   // before the trim and watcher threads (design 3.4)
    if (!mediaTrimWorkerRunning_.load() && !mediaTrimThread_.joinable()) {
        mediaTrimWorkerRunning_.store(true);
        mediaTrimThread_ = std::thread(&ApertarCoreApp::runMediaTrim, this);
    }
    if (!clipMergeWorkerRunning_.load() && !clipMergeThread_.joinable()) {
        // Publish [storage] clip_merge before the first scan: the atomic starts as true, and the T37 block below that
        // refreshes it runs after this, so a camera with the merge off would begin merging at every start.
        refreshBufferRequest();
        clipMergeWorkerRunning_.store(true);
        clipMergeThread_ = std::thread(&ApertarCoreApp::runClipMerge, this);
        clipMerge("start");
    }
    if (!storagePrerollThread_.joinable()) {
        storagePrerollRunning_.store(true, std::memory_order_release);
        storagePrerollThread_ = std::thread(&ApertarCoreApp::runStoragePreroll, this);
    }
    mediaWatcherRunning_.store(true, std::memory_order_release);
    mediaWatcherThread_ = std::thread(&ApertarCoreApp::runMediaWatcher, this);
    if (!bufferEventThread_.joinable()) {
        bufferEventsRunning_.store(true, std::memory_order_release);
        bufferEventThread_ = std::thread(&ApertarCoreApp::runBufferEvents, this);
    }
    if (!bufferSafetyStopThread_.joinable()) {
        bufferSafetyStopRunning_.store(true, std::memory_order_release);
        bufferSafetyStopThread_ = std::thread(&ApertarCoreApp::runBufferSafetyStop, this);
    }

#if APERTARCORE_HAS_JPEG
    if (options_.webPort != 0) {
        {
            std::lock_guard<std::mutex> lock(mjpegMutex_);
            mjpegEncoderRunning_ = true;
            lastWebPreviewCaptureAt_ = {};
        }
        mjpegThread_ = std::thread(&ApertarCoreApp::runMjpegEncoder, this);
    }
#endif

    CameraController::selectCamera(options_.camera);
    if (!secondaryRole()) {
        // The working lens's calibration gives the tuning file its rpi.af at every camera start: its own map, or, for a
        // lens with a focus range but no map, a line from infinity (0 m^-1) to the nearest distance it reports.
        tuning::lensAfSource() = [this]() -> std::optional<tuning::LensAf> {
            const hardware::cef168::Status status = lens_.read(false);
            const hardware::cef168::Entry &lens = status.library.working;
            const auto range = hardware::cef168::focusRange(lens);
            if (!status.present || !range)
                return std::nullopt;
            tuning::LensAf af;
            af.stepFrames = lens.stepFrames.value_or(4);
            if (lens.pwlMap.size() >= 4 && lens.pwlMap.size() % 2 == 0)
                af.map = lens.pwlMap;
            else
                af.map = {0.0, static_cast<double>(range->second),
                          100.0 / std::max(1u, lens.distanceMinCm.value_or(30)), static_cast<double>(range->first)};
            return af;
        };
    }
    if (!camera_.start(options_.mediaRoot, options_.simulateCamera)) {
        stopMjpegEncoder();
        stopPreviewPublisher();
        stopMediaWatcher();
        running_ = false;
        return false;
    }

    mediaTrimSetting_.store(camera_.settings().mediaTrimEnabled);
    stopOnDroppedFrameSetting_.store(camera_.settings().stopOnDroppedFrame);
    publishRelayView("start");   // the relay's first resync reads this (design 4.4)
    // The secondary does not read UI.conf here: it forces photo mode, long exposure and bracketing off, so a stale
    // camera_settings.conf in .config-cam1 cannot leave cam1 in photo mode (design 3.3).
    SharedUiSettingsSnapshot stillSettings = secondaryRole() ? SharedUiSettingsSnapshot() : readSharedUiSettings();
    if (secondaryRole())
        stillSettings.photoBracketingEv = camera_.settings().bracketingEv;   // the EV step is not part of "off"
    if (camera_.settings().photoModeEnabled != stillSettings.photoModeEnabled ||
        camera_.settings().longExposureEnabled != stillSettings.photoLongExposureEnabled ||
        (stillSettings.photoModeEnabled && photoTimelapseSecondsFromValue(stillSettings.photoTimelapse) > 0))
        camera_.setStillExposureMode(stillSettings.photoModeEnabled, stillSettings.photoLongExposureEnabled,
                                    photoTimelapseSecondsFromValue(stillSettings.photoTimelapse));
    if (camera_.settings().bracketingEnabled != stillSettings.photoBracketingEnabled ||
        std::abs(camera_.settings().bracketingEv - stillSettings.photoBracketingEv) > 0.0001) {
        auto next = camera_.settings();
        next.bracketingEnabled = stillSettings.photoBracketingEnabled;
        next.bracketingEv = stillSettings.photoBracketingEv;
        camera_.applyCapturePreset(next);
    }

    // A camera that already has two different timecodes (the UI.conf mode and camera_settings.conf) keeps them
    // apart: fileTimecodeSeparate is written once, so the touch UI does not copy one over the other.
    if (!secondaryRole() && !stillSettings.fileTimecodeSeparate &&
        stillSettings.timecodeMode != (camera_.settings().timecodeMode == TimecodeMode::RecRun ? "Rec Run" : "Free Run")) {
        (void)updateSharedUiGeneralSettings({ { "fileTimecodeSeparate", "true" } });
        std::cerr << "ApertarCore timecode: UI and file timecode differ, kept apart (fileTimecodeSeparate=true)\n";
    }

    if (!controlServer_.start(options_.socketPath, [this](const std::string &line) {
            return handleRequest(line);
        })) {
        camera_.stop();
        stopMjpegEncoder();
        stopPreviewPublisher();
        stopMediaWatcher();
        running_ = false;
        return false;
    }

    if (options_.webPort != 0 &&
        !webServer_.start(options_.webBindAddress, options_.webPort, [this](const WebServer::Request &request) {
            return handleWebRequest(request);
        })) {
        controlServer_.stop();
        camera_.stop();
        stopMjpegEncoder();
        stopPreviewPublisher();
        stopMediaWatcher();
        running_ = false;
        return false;
    }

    if (!secondaryRole() && !triggerOutput_.start() && !triggerOutput_.lastError().empty()) {
        std::cerr << "ApertarCore trigger output disabled: "
                  << triggerOutput_.lastError() << "\n";
    }

    appliedHardwareText_ = hardware::configStore().currentText();   // T39: what the drivers below start from
    gpioInput_.setSeenCallback([this](const std::string &key) { noteInputSeen(key); });          // T42 Listen
    neoRotary4Input_.setSeenCallback([this](const std::string &key) { noteInputSeen(key); });
    pcf8574Input_.setSeenCallback([this](const std::string &key) { noteInputSeen(key); });
    if (!secondaryRole()) {   // the secondary has no inputs, no power button and no tally (design 3.3)
        pcf8574Input_.start();
        neoRotary4Input_.start();
        gpioInput_.start();
        if (!options_.simulateCamera)
            standbyPowerButton_.start();
        groveAnalogInput_.start();
    }

    if (!secondaryRole() && !recordingIndicatorOutput_.start() && !recordingIndicatorOutput_.lastError().empty()) {
        std::cerr << "ApertarCore recording indicator LED disabled: "
                  << recordingIndicatorOutput_.lastError() << "\n";
    }
    recordingIndicatorOutput_.setRecordingActive(camera_.isRecording() || soundRecordingActive() || cam1OnlyTakeActive());
    recordingIndicatorOutput_.setStillExposureActive(camera_.stillExposureStatus().active);
    syncRecordingTracking(camera_.isRecording());

    // T37: validate the hardware file once, say what it holds, and pin the version Core found. Nothing is changed.
    {
        hardware::HardwareConfigStore &store = hardware::configStore();
        const hardware::StoreInfo info = store.info();
        const std::vector<hwconf::Issue> issues = hwconf::validate(info.text, hardwareConfigFacts());
        const size_t errors = controlsErrorCount(issues);
        controlsErrors_ = errors;
        controlsWarnings_ = issues.size() - errors;
        const bool adopted = !wroteDefault && store.adopt();   // Core's own template is not "as Core first found it"
        refreshBufferRequest();
        std::cerr << "ApertarCore controls: " << hardwareConfigDisplayPath(store.path()) << " " << info.revision << ": "
                  << errors << " errors, " << issues.size() - errors << " warnings"
                  << (adopted ? "; adopted, nothing changed" : "") << "\n";
        if (const hardware::ReplacedInfo replaced = store.replacedByDefault(); replaced.replaced)
            std::cerr << "ApertarCore controls: the file was replaced. " << replaced.reason << " The version " << replaced.source
                      << (replaced.savedAt.empty() ? "" : " at " + replaced.savedAt) << " can be restored: set_controls restore=true.\n";
        for (size_t i = 0; i < issues.size() && i < 10; ++i)
            std::cerr << "ApertarCore controls: " << (issues[i].error ? "error: " : "warning: ") << issues[i].message << "\n";
    }

    if (!secondaryRole()) {   // the controls worker restarts the drivers a controls change touches: none on the secondary
        controlsWorkerRunning_ = true;
        controlsThread_ = std::thread(&ApertarCoreApp::runControlsWorker, this);
        ensureLensNode();
        // The lens quick tick (250 ms): the focus distance and the serial values follow the lens, not during a take.
        lens_.start([this] { return !recordingGateActive(); }, [this] { publishEvent("{\"event\":\"lens\"}"); });
    }

    publishEvent("{\"event\":\"camera_state\",\"state\":\"ready\"}");
    return true;
}

void ApertarCoreApp::stop()
{
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        if (!running_.exchange(false))
            return;
    }

    publishEvent("{\"event\":\"camera_state\",\"state\":\"stopping\"}");
    cam1Client_.stop();   // ends a busy wait on the command thread, too
    controlsWorkerRunning_ = false;            // T39: before the drivers, so it cannot start one again
    wakeControlsWorker();
    if (controlsThread_.joinable())
        controlsThread_.join();
    lens_.stop();
    pcf8574Input_.stop();
    standbyPowerButton_.stop();
    neoRotary4Input_.stop();
    gpioInput_.stop();
    groveAnalogInput_.stop();
    hardwareScriptRunner_.stop();
    recordingIndicatorOutput_.stop();
    triggerOutput_.stop();
    stopSoundRecording();
    stopStoragePreroll();   // before the camera goes: a running pre-roll ends and deletes its clip
    camera_.stop();
    stopMjpegEncoder();
    stopPreviewPublisher();
    stopMediaWatcher();
    webServer_.stop();
    controlServer_.stop();
    syncRecordingTracking(false);
    joinMediaSpeedTest();
    waitCv_.notify_all();
    if (!options_.simulateCamera && !secondaryRole() && std::filesystem::exists("/run/apertar-standby-low-power/settings")) {
        const auto result = standbyLowPower("restore");
        if (result.exitCode != 0)
            std::cerr << "Apertar low-power shutdown recovery: " << result.output << '\n';
    }
    if (!options_.simulateCamera && !secondaryRole() && std::filesystem::exists("/run/apertar-standby-usb/ports")) {
        const auto result = standbyUsbPower("on");
        if (result.exitCode != 0)
            std::cerr << "Apertar standby USB shutdown recovery: " << result.output << '\n';
    }
}

void ApertarCoreApp::enqueuePreviewFrame(PreviewFrameDescriptor frame)
{
    if (frame.registration && frame.fd < 0)
        return;

    if (frame.registration)
        updateWebPreviewRegistration(frame);

    std::optional<PreviewFrameDescriptor> webPreviewFrame;
    if (!frame.registration && mjpegClientCount_.load(std::memory_order_relaxed) > 0)
        webPreviewFrame = frame;

    {
        std::lock_guard<std::mutex> lock(previewMutex_);
        if (!previewPublisherRunning_) {
            closeOwnedPreviewFrame(&frame);
            return;
        }

        if (frame.registration) {
            auto existing = registeredPreviewFrames_.find(frame.slotIndex);
            if (existing != registeredPreviewFrames_.end())
                closeOwnedPreviewFrame(&existing->second);

            PreviewFrameDescriptor cachedFrame = std::move(frame);
            PreviewFrameDescriptor sendFrame = duplicatePreviewFrameDescriptor(cachedFrame);
            registeredPreviewFrames_[cachedFrame.slotIndex] = std::move(cachedFrame);
            if (sendFrame.fd >= 0) {
                pendingPreviewRegistrations_.push_back(std::move(sendFrame));
                previewCv_.notify_one();
            }
            return;
        }

        if (pendingPreviewFrame_)
            closeOwnedPreviewFrame(&*pendingPreviewFrame_);

        PreviewFrameDescriptor latestMarker = frame;
        latestMarker.fd = -1;
        for (int &planeFd : latestMarker.planeFds)
            planeFd = -1;
        lastPreviewFrame_ = latestMarker;

        pendingPreviewFrame_ = std::move(frame);
        previewCv_.notify_one();
    }

    if (webPreviewFrame.has_value())
        captureWebPreviewFrame(*webPreviewFrame);
}

void ApertarCoreApp::enqueueCurrentPreviewRegistrations()
{
    std::lock_guard<std::mutex> lock(previewMutex_);
    if (!previewPublisherRunning_ || registeredPreviewFrames_.empty())
        return;

    bool queuedAny = false;
    for (const auto &[slotIndex, frame] : registeredPreviewFrames_) {
        (void)slotIndex;
        PreviewFrameDescriptor sendFrame = duplicatePreviewFrameDescriptor(frame);
        if (sendFrame.fd < 0)
            continue;
        pendingPreviewRegistrations_.push_back(std::move(sendFrame));
        queuedAny = true;
    }

    if (queuedAny)
        previewCv_.notify_one();

    if (lastPreviewFrame_) {
        if (pendingPreviewFrame_)
            closeOwnedPreviewFrame(&*pendingPreviewFrame_);
        pendingPreviewFrame_ = *lastPreviewFrame_;
        previewCv_.notify_one();
    }
}

void ApertarCoreApp::wait()
{
    std::unique_lock<std::mutex> lock(waitMutex_);
    int previousTimeout = -1;
    while (running_.load() && !shutdownRequested_.load()) {
        if (waitCv_.wait_for(lock, std::chrono::seconds(1), [this]() {
                return !running_.load() || shutdownRequested_.load();
            }))
            break;
        lock.unlock();
        {
            std::lock_guard commandLock(commandMutex_);
            if (camera_.checkRecordingFailure()) endFailedTake();
        }
        if (secondaryRole()) {   // no idle-standby timer on the secondary (design 3.3); the loop and the check above stay
            lock.lock();
            continue;
        }
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const int timeout = readSharedUiSettings().standbyTimeoutSeconds;
        if (timeout != previousTimeout || camera_.isRecording() ||
            camera_.timelapseActive() || soundRecordingActive() || cam1RecordingActive()) {
            lastUserActivityMs_.store(now);
            previousTimeout = timeout;
        }
        if (timeout > 0 && camera_.state() == CameraState::Ready &&
            now - lastUserActivityMs_.load() >= int64_t(timeout) * 1000) {
            ControlCommand command;
            command.name = "enter_standby";
            command.id = -1;
            command.fields["idle_timeout"] = std::to_string(timeout);
            handleCommand(command);
        }
        lock.lock();
    }
}

std::string ApertarCoreApp::handleRequest(const std::string &line)
{
    const ParseResult parsed = parseControlCommand(line);
    if (!parsed.ok)
        return errorReply(-1, parsed.error);

    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        collectingCommandEvents_ = true;
        pendingCommandEvents_.clear();
    }

    std::string reply = handleCommand(parsed.command);

    std::vector<std::string> events;
    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        events = std::move(pendingCommandEvents_);
        pendingCommandEvents_.clear();
        collectingCommandEvents_ = false;
    }

    for (const std::string &event : events) {
        reply.push_back('\n');
        reply += event;
    }

    return reply;
}

std::string ApertarCoreApp::handleWebCommand(const std::string &payload)
{
    const ParseResult parsed = parseControlCommand(payload);
    if (!parsed.ok)
        return errorReply(-1, parsed.error);
    return handleCommand(parsed.command);
}

WebServer::Response ApertarCoreApp::handleWebRequest(const WebServer::Request &request)
{
    // Every POST on the secondary's port is refused before any route logic (design 3.3, P12): GETs stay.
    if (secondaryRole() && request.method == "POST") {
        WebServer::Response response;
        response.status = 403;
        response.contentType = "text/plain; charset=utf-8";
        response.body = commandclasses::kSecondaryRefusal;
        return response;
    }
    // Playback and downloads are held (409) while a take, a write, the speed test, standby or missing media needs the card.
    const auto holdResponse = [](const std::string &hold) {
        WebServer::Response response;
        response.status = 409;
        response.contentType = "application/json; charset=utf-8";
        const char *sentence = hold == "writing" ? "Wait for the current capture to finish writing to media."
            : hold == "media_test" ? "Wait for the media speed test to finish first."
            : hold == "standby" ? "Wake the camera first."
            : hold == "media" ? "Mount media first."
            : "Stop recording or the timelapse before playing or downloading media.";
        response.body = errorReply(-1, sentence);
        return response;
    };

    if (request.method == "OPTIONS") {
        WebServer::Response response;
        response.status = 204;
        response.contentType = "text/plain; charset=utf-8";
        return response;
    }

    if (request.method == "GET" && (request.path == "/" || request.path == "/index.html")) {
        WebServer::Response response;
        response.contentType = "text/html; charset=utf-8";
        response.body = std::string(webControlPageHtml());
        return response;
    }

    if (request.method == "GET" && request.path == "/preview.mjpeg") {
        WebServer::Response response;
#if APERTARCORE_HAS_JPEG
        response.contentType = "multipart/x-mixed-replace; boundary=frame";
        response.streaming = true;
        response.headers.push_back({"X-Accel-Buffering", "no"});
        response.streamWriter = [this](int clientFd) { streamMjpeg(clientFd); };
#else
        response.status = 503;
        response.contentType = "application/json; charset=utf-8";
        response.body = errorReply(-1, "MJPEG preview support was not compiled in.");
#endif
        return response;
    }

    if (request.method == "GET" && request.path.rfind("/icons/", 0) == 0) {
        const std::string requestedName = request.path.substr(std::string("/icons/").size());
        if (requestedName.empty() ||
            requestedName.find('/') != std::string::npos ||
            requestedName.find('\\') != std::string::npos ||
            requestedName.find("..") != std::string::npos) {
            WebServer::Response response;
            response.status = 404;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Icon not found.");
            return response;
        }

        if (const auto iconsDir = webIconsDirectory()) {
            const std::filesystem::path iconPath = *iconsDir / requestedName;
            if (const auto bytes = readBinaryFileString(iconPath)) {
                WebServer::Response response;
                response.contentType = "image/png";
                response.body = *bytes;
                return response;
            }
        }

        WebServer::Response response;
        response.status = 404;
        response.contentType = "application/json; charset=utf-8";
        response.body = errorReply(-1, "Icon not found.");
        return response;
    }

    // The write buffer, polled at about 4 Hz by the WebUI. Lock-free: no commandMutex_, no controller mutex.
    if (request.method == "GET" && request.path == "/api/buffer") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        const auto buffer = camera_.frameBufferStatus();
        response.body = "{" + bufferMembers(buffer.used, buffer.capacity, buffer.mode) +
            ",\"recording\":" + (buffer.recording && !bufferbudget::safetyStopState().active.load(std::memory_order_acquire) ? "true" : "false") +
            ",\"recording_dropped_frames\":" + std::to_string(camera_.recordingDroppedFrames()) +   // remotes' tally blinks
            ",\"audio_input_level\":" + std::to_string(webAudioInputLevel()) + "}";
        return response;
    }

    if (request.method == "GET" && request.path == "/api/state") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = buildWebStateJson();
        return response;
    }

    if (request.method == "GET" && request.path == "/api/media") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = buildMediaLibraryJson();
        return response;
    }

    if (request.method == "GET" && request.path == "/api/media/clip") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        const auto requestedKind = queryParameterValue(request.query, "kind");
        const auto requestedId = queryParameterValue(request.query, "id");
        const std::filesystem::path mediaRoot(options_.mediaRoot);
        const auto itemPath = requestedId ? resolveMediaLibraryPath(mediaRoot, *requestedId) : std::nullopt;
        if (!requestedKind || *requestedKind != "folder" || !itemPath || !std::filesystem::is_directory(*itemPath)) {
            response.status = 404;
            response.body = errorReply(-1, "Clip not found.");
            return response;
        }
        // The hold first, before anything reads the card: the last cached facts, or 409.
        const std::string hold = playbackHoldReason();
        playback::ClipFacts facts;
        if (!hold.empty()) {
            if (!clipFactsCache().peek(*itemPath, facts) || !facts.ok)
                return holdResponse(hold);
        } else {
            facts = clipFactsCache().get(*itemPath, clipMergeIsActive(itemPath->filename().string()));
            if (!facts.ok) {
                response.status = 404;
                response.body = errorReply(-1, facts.error.empty() ? "Clip not found." : facts.error);
                return response;
            }
        }
        response.body = clipInfoJson(*requestedId, *itemPath, facts, hold);
        return response;
    }

    if (request.method == "GET" && request.path == "/api/media/frame") {
        // T48: one picture of a cDNG clip, by frame number. The hold first: nothing reads the card in a take.
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        const auto requestedKind = queryParameterValue(request.query, "kind");
        const auto requestedId = queryParameterValue(request.query, "id");
        const auto requestedN = queryParameterValue(request.query, "n");
        const auto requestedW = queryParameterValue(request.query, "w");
        const auto requestedV = queryParameterValue(request.query, "v");
        const auto toNumber = [](const std::optional<std::string> &text, uint64_t &out) {
            if (!text || text->empty() || text->size() > 18 || text->find_first_not_of("0123456789") != std::string::npos)
                return false;
            out = std::stoull(*text);
            return true;
        };
        uint64_t number = 0, width = 0;
        if (!requestedKind || *requestedKind != "folder" || !requestedId || !toNumber(requestedN, number) ||
            !toNumber(requestedW, width) || !playback::allowedFrameWidth(static_cast<uint32_t>(width))) {
            response.status = 400;
            response.body = errorReply(-1, "A frame needs kind=folder, id, n and a width of 320, 480, 640, 960, 1280 or 1920.");
            return response;
        }
        if (const std::string hold = playbackHoldReason(); !hold.empty())
            return holdResponse(hold);
        const std::filesystem::path mediaRoot(options_.mediaRoot);
        const auto itemPath = resolveMediaLibraryPath(mediaRoot, *requestedId);
        if (!itemPath || !std::filesystem::is_directory(*itemPath)) {
            response.status = 410;
            response.body = errorReply(-1, "This clip was removed.");
            return response;
        }
        const playback::ClipFacts facts = clipFactsCache().get(*itemPath, clipMergeIsActive(itemPath->filename().string()));
        if (!facts.ok) {
            response.status = 404;
            response.body = errorReply(-1, facts.error.empty() ? "Clip not found." : facts.error);
            return response;
        }
        if (requestedV && *requestedV != facts.token) {
            response.status = 404;
            response.body = errorReply(-1, "The clip changed. Refresh Media.");
            return response;
        }
        const playback::FrameOut frame = playback::frameJpeg(
            *requestedId, *itemPath, facts.frames, number, static_cast<uint32_t>(width), facts.token,
            [] { return playbackYield().active(playbackNowMs()); });
        if (frame.status != 200) {
            // The read stopped because a take, a media test or an eject began: name the hold.
            if (frame.status == 409)
                return holdResponse(playbackHoldReason());
            response.status = frame.status;
            if (frame.busy)
                response.body = errorReply(-1, "Playback is busy. Try again in a moment.");
            else
                response.body = errorReply(-1, frame.error);
            return response;
        }
        response.contentType = "image/jpeg";
        response.body.assign(reinterpret_cast<const char *>(frame.jpeg.data()), frame.jpeg.size());
        response.headers.push_back({"X-Frame-Number", std::to_string(frame.number)});
        response.headers.push_back({"X-Frame-Index", std::to_string(frame.index)});
        response.headers.push_back({"X-Frame-Count", std::to_string(frame.count)});
        response.headers.push_back({"X-Histogram", frame.histogram});
        response.headers.push_back({"X-Frame-Source", frame.fromCache ? "cache" : "decode"});
        char decodeBuf[32];
        std::snprintf(decodeBuf, sizeof decodeBuf, "%.1f", frame.decodeMs);
        response.headers.push_back({"X-Decode-Ms", decodeBuf});
        return response;
    }

    if (request.method == "GET" && request.path == "/api/media/file") {
        // T51: a take's WAV, with HTTP Range so the browser can seek. Only <name>.wav inside the clip folder; the
        // hold first; the stream stops within one chunk when a take starts.
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        const auto requestedKind = queryParameterValue(request.query, "kind");
        const auto requestedId = queryParameterValue(request.query, "id");
        const auto requestedName = queryParameterValue(request.query, "name");
        const auto lower = [](std::string s) { std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); }); return s; };
        if (!requestedKind || *requestedKind != "folder" || !requestedId || !requestedName || requestedName->size() < 5 ||
            lower(*requestedName).compare(requestedName->size() - 4, 4, ".wav") != 0 ||
            requestedName->find_first_of("/\\") != std::string::npos || requestedName->find("..") != std::string::npos ||
            requestedName->find('\0') != std::string::npos) {
            response.status = 400;
            response.body = errorReply(-1, "A sound request needs kind=folder, id and the name of a .wav file in the clip.");
            return response;
        }
        if (const std::string hold = playbackHoldReason(); !hold.empty())
            return holdResponse(hold);
        const auto itemPath = resolveMediaLibraryPath(std::filesystem::path(options_.mediaRoot), *requestedId);
        std::error_code ec;
        const std::filesystem::path file = itemPath ? *itemPath / *requestedName : std::filesystem::path();
        const auto status = itemPath ? std::filesystem::symlink_status(file, ec) : std::filesystem::file_status();
        if (!itemPath || ec || !std::filesystem::is_regular_file(status)) {
            response.status = 404;
            response.body = errorReply(-1, "Sound not found.");
            return response;
        }
        const uint64_t size = std::filesystem::file_size(file, ec);
        if (ec) {
            response.status = 404;
            response.body = errorReply(-1, "Sound not found.");
            return response;
        }
        uint64_t first = 0, last = size ? size - 1 : 0;
        bool satisfiable = true, ranged = false;
        if (const auto range = request.headers.find("range"); range != request.headers.end())
            ranged = parseSingleByteRange(range->second, size, &first, &last, &satisfiable);
        response.contentType = "audio/wav";
        response.headers.push_back({"Accept-Ranges", "bytes"});
        if (ranged && !satisfiable) {
            response.status = 416;
            response.contentType = "application/json; charset=utf-8";
            response.headers.push_back({"Content-Range", "bytes */" + std::to_string(size)});
            response.body = errorReply(-1, "Range not satisfiable.");
            return response;
        }
        if (ranged) {
            response.status = 206;
            response.headers.push_back({"Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(size)});
        }
        response.headers.push_back({"Content-Length", std::to_string(size ? last - first + 1 : 0)});
        response.streaming = true;
        response.streamWriter = [file, first, last, size](int clientFd) {
            if (size > 0)
                streamFileRangeToClient(clientFd, file, first, last, playbackYieldActive);
        };
        return response;
    }

    if (request.method == "GET" && request.path == "/api/config") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = buildHardwareConfigFileJson();
        return response;
    }

    if (request.method == "GET" && request.path == "/api/config/history") {
        // The saved versions of the hardware file, newest first; ?name= returns one version's text.
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        hardware::HardwareConfigStore &store = hardware::configStore();
        if (const auto name = queryParameterValue(request.query, "name"); name && !name->empty()) {
            const auto text = store.historyText(*name);
            if (!text) {
                response.status = 404;
                response.body = errorReply(-1, "No saved version called " + *name + ".");
                return response;
            }
            response.body = okReply(-1, "\"name\":\"" + escapeJson(*name) + "\",\"text\":\"" + escapeJson(*text) + "\"");
            return response;
        }
        std::ostringstream body;
        body << "\"revision\":\"" << escapeJson(store.currentRevision()) << "\",\"history\":[";
        const auto entries = store.history();
        for (size_t i = 0; i < entries.size(); ++i)
            body << (i ? "," : "") << "{\"name\":\"" << escapeJson(entries[i].name) << "\",\"saved_at\":\"" << escapeJson(entries[i].savedAt)
                 << "\",\"by\":\"" << escapeJson(entries[i].by) << "\",\"revision\":\"" << escapeJson(entries[i].revision) << "\"}";
        body << "]";
        response.body = okReply(-1, body.str());
        return response;
    }

    if (request.method == "POST" && request.path == "/api/config") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        std::string errorMessage;
        if (!checkHardwareConfigText(request.body, &errorMessage)) {
            response.status = 400;
            response.body = errorReply(-1, errorMessage);
            return response;
        }

        // The page names the revision it loaded, to be refused when the file is newer. Without it the text is
        // saved over the current file, as in 1.6.0.
        hardware::HardwareConfigStore &store = hardware::configStore();
        const auto revisionHeader = request.headers.find("x-apertar-revision");
        const std::string base = revisionHeader != request.headers.end() ? revisionHeader->second : store.currentRevision();

        hardware::StoreFlags flags;
        flags.backup = true;
        const hardware::StoreResult result = store.replace(base, request.body, "webui", flags, hardwareConfigFacts());
        if (!result.ok || result.needsReview) {
            const bool changed = result.needsReview || result.code == "stale" || result.code == "conflict" ||
                result.code == "being_written" || result.code == "locked";
            response.status = changed ? 409 : 400;
            const std::string message = result.needsReview
                ? "The file changed since you loaded it. Reload; your text stays in the box."
                : result.error;
            response.body = errorReply(-1, message);
            return response;
        }
        if (result.written) {
            controlsErrors_ = controlsErrorCount(result.issues);
            controlsWarnings_ = result.issues.size() - controlsErrors_.load();
            wakeControlsWorker();   // T39: the worker restarts what changed; this reply does not wait for it
            refreshBufferRequest();
        }

        const std::string backupPath = result.written && std::filesystem::exists(store.path().string() + ".bak")
            ? store.path().string() + ".bak" : std::string();
        response.body = okReply(
            -1,
            "\"path\":\"" + escapeJson(store.path().string()) + "\""
            + ",\"display_path\":\"" + escapeJson(hardwareConfigDisplayPath(store.path())) + "\""
            + ",\"backup_path\":\"" + escapeJson(backupPath) + "\""
            + ",\"backup_display_path\":\"" + escapeJson(backupPath.empty() ? std::string() : hardwareConfigDisplayPath(backupPath)) + "\""
            + ",\"revision\":\"" + escapeJson(result.revision) + "\""
            + ",\"written\":" + (result.written ? "true" : "false")
            + ",\"errors\":" + std::to_string(controlsErrorCount(result.issues))
            + ",\"issues\":" + controlsIssuesJson(result.issues));
        return response;
    }

    if (request.method == "GET" && request.path == "/api/media/download") {
        if (const std::string hold = playbackHoldReason(); !hold.empty())
            return holdResponse(hold);

        const auto requestedKind = queryParameterValue(request.query, "kind");
        const auto requestedId = queryParameterValue(request.query, "id");
        if (!requestedKind || !requestedId) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Media item is missing.");
            return response;
        }

        const std::string kind = *requestedKind;
        const std::string id = *requestedId;
        const std::filesystem::path mediaRoot(options_.mediaRoot);

        if (kind == "folder") {
            const auto itemPath = resolveMediaLibraryPath(mediaRoot, id);
            if (!itemPath || !std::filesystem::is_directory(*itemPath)) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Media item not found.");
                return response;
            }

            if (zipProgramPath().empty()) {
                WebServer::Response response;
                response.status = 503;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Folder downloads need the zip package installed.");
                return response;
            }

            WebServer::Response response;
            const std::string folderName = itemPath->filename().string();
            std::error_code ec;
            const auto relative = std::filesystem::relative(*itemPath, mediaRoot, ec);
            if (ec || relative.empty() || !isSafeMediaRelativeId(relative.lexically_normal().string())) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Media item not found.");
                return response;
            }
            const std::string relativeEntry = relative.lexically_normal().string();
            response.contentType = "application/zip";
            response.streaming = true;
            response.headers.push_back({
                "Content-Disposition",
                "attachment; filename=\"" + sanitizeDownloadFileName(folderName) + ".zip\""
            });
            response.streamWriter = [mediaRoot, relativeEntry](int clientFd) {
                streamZipArchiveToClient(clientFd, mediaRoot, {relativeEntry}, playbackYieldActive);
            };
            return response;
        }

        if (kind == "still") {
            const std::vector<std::filesystem::path> files = stillGroupFilesForId(mediaRoot, id);
            if (files.empty()) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Still not found.");
                return response;
            }

            if (files.size() == 1) {
                WebServer::Response response;
                const std::filesystem::path filePath = files.front();
                response.contentType = mediaContentTypeForFile(filePath);
                response.streaming = true;
                response.headers.push_back({
                    "Content-Disposition",
                    "attachment; filename=\"" + sanitizeDownloadFileName(filePath.filename().string()) + "\""
                });
                response.streamWriter = [filePath](int clientFd) {
                    streamFileToClient(clientFd, filePath, playbackYieldActive);
                };
                return response;
            }

            if (zipProgramPath().empty()) {
                WebServer::Response response;
                response.status = 503;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Grouped still downloads need the zip package installed.");
                return response;
            }

            std::vector<std::string> relativeFiles;
            relativeFiles.reserve(files.size());
            std::error_code ec;
            for (const auto &file : files) {
                const auto relative = std::filesystem::relative(file, mediaRoot, ec);
                if (!ec)
                    relativeFiles.push_back(relative.string());
                ec.clear();
            }

            WebServer::Response response;
            const std::string stemName = std::filesystem::path(id).filename().string();
            response.contentType = "application/zip";
            response.streaming = true;
            response.headers.push_back({
                "Content-Disposition",
                "attachment; filename=\"" + sanitizeDownloadFileName(stemName) + ".zip\""
            });
            response.streamWriter = [mediaRoot, relativeFiles](int clientFd) {
                streamZipArchiveToClient(clientFd, mediaRoot, relativeFiles, playbackYieldActive);
            };
            return response;
        }

        if (kind == "image") {
            const auto imagePath = sdBackupImagePath(mediaRoot, id);
            if (!imagePath) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "SD image not found.");
                return response;
            }
            return sdBackupImageResponse(*imagePath);
        }

        WebServer::Response response;
        response.status = 400;
        response.contentType = "application/json; charset=utf-8";
        response.body = errorReply(-1, "Unsupported media item type.");
        return response;
    }

    // The newest SD backup image as a download.
    if (request.method == "GET" && request.path == "/api/sd-backup/download") {
        if (sdBackupRunning_.load()) {
            WebServer::Response response;
            response.status = 409;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "The SD backup is running. Download starts after the backup finishes.");
            return response;
        }
        if (const std::string hold = playbackHoldReason(); !hold.empty())
            return holdResponse(hold);
        const std::filesystem::path mediaRoot(options_.mediaRoot);
        const auto images = listSdBackupImages(mediaRoot);
        if (images.empty()) {
            WebServer::Response response;
            response.status = 404;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "No SD image on the recording drive.");
            return response;
        }
        return sdBackupImageResponse(mediaRoot / images.front().first);
    }

    if (request.method == "GET" && request.path == "/api/media/download-selected") {
        if (const std::string hold = playbackHoldReason(); !hold.empty())
            return holdResponse(hold);

        std::string errorMessage;
        const std::vector<MediaSelection> selections = mediaSelectionsFromQuery(request.query, &errorMessage);
        if (selections.empty()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage.empty() ? "Select at least one media item." : errorMessage);
            return response;
        }

        const std::filesystem::path mediaRoot(options_.mediaRoot);
        const auto relativeEntries = mediaSelectionZipEntries(mediaRoot, selections, &errorMessage);
        if (!relativeEntries) {
            WebServer::Response response;
            response.status = 404;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage.empty() ? "Selected media not found." : errorMessage);
            return response;
        }

        if (zipProgramPath().empty()) {
            WebServer::Response response;
            response.status = 503;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Selected downloads need the zip package installed.");
            return response;
        }

        WebServer::Response response;
        response.contentType = "application/zip";
        response.streaming = true;
        response.headers.push_back({
            "Content-Disposition",
            "attachment; filename=\"Apertar-Media-Selection.zip\""
        });
        response.streamWriter = [mediaRoot, entries = *relativeEntries](int clientFd) {
            streamZipArchiveToClient(clientFd, mediaRoot, entries, playbackYieldActive);
        };
        return response;
    }

    if (request.method == "GET" && request.path == "/api/presets") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = buildPresetLibraryJson();
        return response;
    }

    if (request.method == "GET" && request.path.rfind("/api/presets/download/", 0) == 0) {
        const std::string encodedFileName =
            request.path.substr(std::string("/api/presets/download/").size());
        const std::string fileName = urlDecodeComponent(encodedFileName);

        if (const auto presetPath = findPresetFileByName(fileName)) {
            if (const auto bytes = readBinaryFileString(*presetPath)) {
                WebServer::Response response;
                response.contentType = "application/json; charset=utf-8";
                response.body = *bytes;
                response.headers.push_back({
                    "Content-Disposition",
                    "attachment; filename=\"" + fileName + "\""
                });
                return response;
            }
        }

        WebServer::Response response;
        response.status = 404;
        response.contentType = "application/json; charset=utf-8";
        response.body = errorReply(-1, "Preset not found.");
        return response;
    }

    if (request.method == "POST" &&
        (request.path == "/api/presets/import" || request.path.rfind("/api/presets/import/", 0) == 0)) {
        std::string uploadedFileName;
        if (request.path == "/api/presets/import") {
            if (const auto fromQuery = queryParameterValue(request.query, "name")) {
                uploadedFileName = *fromQuery;
            } else if (const auto headerIt = request.headers.find("x-preset-filename");
                       headerIt != request.headers.end()) {
                uploadedFileName = headerIt->second;
            }
        } else {
            const std::string encodedFileName =
                request.path.substr(std::string("/api/presets/import/").size());
            uploadedFileName = urlDecodeComponent(encodedFileName);
        }

        if (uploadedFileName.empty()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Preset file name is missing.");
            return response;
        }

        std::string importedName;
        bool alreadyExists = false;
        std::string errorMessage;
        if (!importPresetFileToCamera(uploadedFileName,
                                      request.body,
                                      &importedName,
                                      &alreadyExists,
                                      &errorMessage)) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage);
            return response;
        }

        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = okReply(
            -1,
            "\"imported_name\":\"" + escapeJson(importedName) + "\""
            + std::string(",\"already_exists\":") + (alreadyExists ? "true" : "false"));
        return response;
    }

    if (request.method == "POST" && request.path == "/api/presets/save") {
        const auto requestedName = queryParameterValue(request.query, "name");
        if (!requestedName || trimAscii(*requestedName).empty()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Preset name is missing.");
            return response;
        }

        std::string savedName;
        std::string savedFileName;
        bool overwritten = false;
        std::string errorMessage;
        if (!saveCurrentPresetToCamera(*requestedName,
                                       camera_.settings(),
                                       &savedName,
                                       &savedFileName,
                                       &overwritten,
                                       &errorMessage)) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage);
            return response;
        }

        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = okReply(
            -1,
            "\"saved_name\":\"" + escapeJson(savedName) + "\""
            + ",\"file_name\":\"" + escapeJson(savedFileName) + "\""
            + std::string(",\"overwritten\":") + (overwritten ? "true" : "false"));
        return response;
    }

    if (request.method == "POST" && request.path == "/api/presets/delete") {
        const auto requestedFile = queryParameterValue(request.query, "file");
        if (!requestedFile || requestedFile->empty()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Preset file name is missing.");
            return response;
        }

        std::string deletedName;
        std::string errorMessage;
        if (!deletePresetFileFromCamera(*requestedFile, &deletedName, &errorMessage)) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage);
            return response;
        }

        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = okReply(-1, "\"deleted_name\":\"" + escapeJson(deletedName) + "\"");
        return response;
    }

    if (request.method == "POST" && request.path == "/api/media/delete") {
        const auto requestedKind = queryParameterValue(request.query, "kind");
        const auto requestedId = queryParameterValue(request.query, "id");
        if (!requestedKind || !requestedId) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Media item is missing.");
            return response;
        }

        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive() || cam1RecordingActive()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Stop recording before deleting media.");
            return response;
        }
        if (camera_.mediaWritesPending()) {
            WebServer::Response response;
            response.status = 409;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Wait for the current capture to finish writing to media.");
            return response;
        }
        const MediaDeleteScope deleteScope(mediaDeleteActive_);
        waitForClipMerge("media_delete", 0);   // the merge worker leaves the clip before it goes (at most one rename)
        const uint64_t freeBeforeDelete = mediaFreeBytesNow(options_.mediaRoot);

        const std::string kind = *requestedKind;
        const std::string id = *requestedId;
        const std::filesystem::path mediaRoot(options_.mediaRoot);
        std::error_code ec;
        uintmax_t removedCount = 0;

        if (kind == "folder") {
            const auto itemPath = resolveMediaLibraryPath(mediaRoot, id);
            if (!itemPath || !std::filesystem::is_directory(*itemPath)) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Media item not found.");
                return response;
            }
            removedCount = std::filesystem::remove_all(*itemPath, ec);
        } else if (kind == "still") {
            const std::vector<std::filesystem::path> files = stillGroupFilesForId(mediaRoot, id);
            if (files.empty()) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "Still not found.");
                return response;
            }
            for (const auto &file : files) {
                if (std::filesystem::remove(file, ec))
                    ++removedCount;
                if (ec)
                    break;
            }
        } else if (kind == "image") {
            const auto imagePath = sdBackupImagePath(mediaRoot, id);
            if (!imagePath) {
                WebServer::Response response;
                response.status = 404;
                response.contentType = "application/json; charset=utf-8";
                response.body = errorReply(-1, "SD image not found.");
                return response;
            }
            if (std::filesystem::remove(*imagePath, ec))
                ++removedCount;
        } else {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Unsupported media item type.");
            return response;
        }

        if (ec) {
            WebServer::Response response;
            response.status = 500;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Could not delete media: " + ec.message());
            return response;
        }

        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        sdBackupLatestScanMs_.store(0);   // an SD image may have gone
        trimMediaAfterDelete(freeBeforeDelete);   // a request only; the worker waits until the delete scope has ended
        response.body = okReply(-1, "\"removed_count\":" + std::to_string(static_cast<uint64_t>(removedCount)));
        return response;
    }

    if (request.method == "POST" && request.path == "/api/media/delete-selected") {
        std::string errorMessage;
        const std::vector<MediaSelection> selections = mediaSelectionsFromQuery(request.query, &errorMessage);
        if (selections.empty()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage.empty() ? "Select at least one media item." : errorMessage);
            return response;
        }

        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive() || cam1RecordingActive()) {
            WebServer::Response response;
            response.status = 400;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Stop recording before deleting media.");
            return response;
        }
        if (camera_.mediaWritesPending()) {
            WebServer::Response response;
            response.status = 409;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Wait for the current capture to finish writing to media.");
            return response;
        }
        const MediaDeleteScope deleteScope(mediaDeleteActive_);
        waitForClipMerge("media_delete", 0);   // the merge worker leaves the clip before it goes (at most one rename)
        const uint64_t freeBeforeDelete = mediaFreeBytesNow(options_.mediaRoot);

        const std::filesystem::path mediaRoot(options_.mediaRoot);
        const auto targets = mediaSelectionDeletionTargets(mediaRoot, selections, &errorMessage);
        if (!targets) {
            WebServer::Response response;
            response.status = 404;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, errorMessage.empty() ? "Selected media not found." : errorMessage);
            return response;
        }

        std::error_code ec;
        uintmax_t removedCount = 0;
        for (const auto &folder : targets->folders) {
            removedCount += std::filesystem::remove_all(folder, ec);
            if (ec)
                break;
        }
        if (!ec) {
            for (const auto &file : targets->files) {
                if (std::filesystem::remove(file, ec))
                    ++removedCount;
                if (ec)
                    break;
            }
        }

        if (ec) {
            WebServer::Response response;
            response.status = 500;
            response.contentType = "application/json; charset=utf-8";
            response.body = errorReply(-1, "Could not delete selected media: " + ec.message());
            return response;
        }

        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        sdBackupLatestScanMs_.store(0);   // an SD image may have gone
        trimMediaAfterDelete(freeBeforeDelete);
        response.body = okReply(
            -1,
            "\"removed_count\":" + std::to_string(static_cast<uint64_t>(removedCount)) +
            ",\"item_count\":" + std::to_string(static_cast<uint64_t>(selections.size())));
        return response;
    }

    // System pane, Boot config card: reads /boot/firmware/config.txt (bootConfigGet above); it saves with set_boot_config.
    if (request.method == "GET" && request.path == "/api/boot-config") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = bootConfigGet();
        return response;
    }

    // An uploaded config.txt, read with this Pi's board rules and not written anywhere (the card's Upload).
    if (request.method == "POST" && request.path == "/api/boot-config/parse") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        if (request.body.empty() || request.body.size() > 65536 || request.body.find('\0') != std::string::npos) {
            response.status = 400;
            response.body = errorReply(-1, "Upload a config.txt (text, at most 64 KiB).");
            return response;
        }
        const bootconf::Facts facts = bootConfigFacts();
        const bootconf::State state = bootconf::readState(bootconf::parseDocument(request.body, facts.board), facts.board);
        response.body = okReply(-1, "\"state\":" + bootconf::stateJson(state, facts));
        return response;
    }

    if (request.method == "POST" && request.path == "/api/command") {
        WebServer::Response response;
        response.contentType = "application/json; charset=utf-8";
        response.body = handleWebCommand(request.body);
        return response;
    }

    WebServer::Response response;
    response.status = request.method == "GET" || request.method == "POST" ? 404 : 405;
    response.contentType = "application/json; charset=utf-8";
    response.body = errorReply(-1, response.status == 404 ? "Not found." : "Method not allowed.");
    return response;
}

std::string ApertarCoreApp::buildPresetLibraryJson() const
{
    const auto presets = discoverPresetFiles();
    std::ostringstream out;
    out << "{\"ok\":true,\"presets\":[";
    for (size_t i = 0; i < presets.size(); ++i) {
        const auto &preset = presets[i];
        if (i > 0)
            out << ',';
        out << '{'
            << "\"name\":\"" << escapeJson(preset.displayName) << "\""
            << ",\"file_name\":\"" << escapeJson(preset.fileName) << "\""
            << ",\"size_bytes\":" << preset.sizeBytes
            << ",\"size_text\":\"" << escapeJson(preset.sizeText) << "\""
            << ",\"modified_text\":\"" << escapeJson(preset.modifiedText) << "\""
            << ",\"download_url\":\"" << escapeJson(preset.downloadUrl) << "\""
            << '}';
    }
    out << "]}";
    return out.str();
}

std::string ApertarCoreApp::buildMediaLibraryJson() const
{
    const CaptureSettings settings = camera_.settings();
    const bool mediaMounted = isMountedPath(options_.mediaRoot);
    const std::string hold = playbackHoldReason();      // T47: in a hold the list answers from the cache
    const std::vector<MediaLibraryItem> items = mediaMounted
        ? discoverMediaLibraryItems(std::filesystem::path(options_.mediaRoot), settings.fps, !hold.empty())
        : std::vector<MediaLibraryItem>{};

    std::ostringstream out;
    out << "{\"ok\":true"
        << ",\"mounted\":" << (mediaMounted ? "true" : "false")
        << ",\"media_root\":\"" << escapeJson(options_.mediaRoot) << "\""
        << (hold.empty() ? std::string() : ",\"held\":\"" + hold + "\"")
        << ",\"items\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &item = items[i];
        if (i > 0)
            out << ',';
        out << '{'
            << "\"id\":\"" << escapeJson(item.id) << "\""
            << ",\"kind\":\"" << escapeJson(item.kind) << "\""
            << ",\"category\":\"" << escapeJson(item.category) << "\""
            << ",\"type\":\"" << escapeJson(item.type) << "\""
            << ",\"name\":\"" << escapeJson(item.name) << "\""
            << ",\"size_bytes\":" << item.sizeBytes
            << ",\"size_text\":\"" << escapeJson(item.sizeText) << "\""
            << ",\"file_count\":" << item.fileCount
            << ",\"frame_count\":" << item.frameCount
            << ",\"duration_text\":\"" << escapeJson(item.durationText) << "\""
            << ",\"fps_text\":\"" << escapeJson(item.fpsText) << "\""
            << ",\"modified_text\":\"" << escapeJson(item.modifiedText) << "\""
            << ",\"modified_ms\":" << item.modifiedMs
            << ",\"download_url\":\"" << escapeJson(item.downloadUrl) << "\""
            << ",\"format\":\"" << item.format << "\",\"format_label\":\"" << escapeJson(item.formatLabel) << "\""
            << ",\"playable\":" << (item.playable ? "true" : "false") << ",\"play_reason\":\"\""
            << ",\"fps\":" << item.fps << ",\"fps_fallback\":" << (item.fpsFallback ? "true" : "false")
            << ",\"shot_date_text\":\"" << escapeJson(item.shotDateText) << "\",\"shot_ms\":" << item.shotMs
            << ",\"first_number\":" << item.firstNumber << ",\"last_number\":" << item.lastNumber
            << ",\"missing_frames\":" << item.missingFrames << ",\"empty_frames\":" << item.emptyFrames
            << ",\"ramp\":" << (item.ramp ? "true" : "false") << ",\"has_audio\":" << (item.hasAudio ? "true" : "false")
            << ",\"token\":\"" << item.token << "\",\"timecode_start\":\"" << item.timecodeStart << "\""
            << '}';
    }
    out << "]}";
    return out.str();
}

int ApertarCoreApp::webAudioInputLevel() const
{
    return soundRecordingActive_.load(std::memory_order_relaxed) ? soundInputLevel_.load(std::memory_order_relaxed)
                                                                 : camera_.audioInputLevel();
}

std::string ApertarCoreApp::buildWebStateJson() const
{
    const PhaseLockStatus phaseLockStatus = camera_.phaseLockStatus();
    const auto mediaWrite = camera_.mediaWriteStatus();
    const auto bufferStatus = camera_.frameBufferStatus();
    const CameraState cameraState = camera_.state();
    const CaptureSettings settings = camera_.settings();
    const bool soundRecording = soundRecordingActive();
    const bool recording = camera_.isRecording() || soundRecording || cam1OnlyTakeActive();
    const bool timelapseActive = camera_.timelapseActive();
    const double timelapseIntervalSeconds = camera_.timelapseIntervalSeconds();
    const std::string sensorName = camera_.sensorName();
    const auto sensorBinning = camera_.sensorBinning();
    const bool mediaMounted = isMountedPath(options_.mediaRoot);
    const MediaSnapshot mediaSnap = mediaSnapshot();
    const MediaProfile mediaProf = mediaProfile();
    const std::string mountedDevice = mediaMounted ? mountedDeviceForPath(options_.mediaRoot) : std::string();
    const std::string mountedVolumeLabel = mediaMounted ? volumeLabelForDevicePath(mountedDevice) : std::string();
    // The mount table keeps a pulled or dead medium listed; say what the watcher
    // knows, so the capture strip and the media cards never show a type label
    // for a take that cannot reach a card (T20 Step 4).
    const std::string mediaTypeLabel = mediaSnap.state == MediaSnapshot::State::Removed
        ? std::string("Media Removed")
        : mediaSnap.state == MediaSnapshot::State::Error
            ? std::string("Media Error")
            : mediaMounted
                ? mediaTypeLabelForDeviceAndVolumeLabel(mountedDevice, mountedVolumeLabel)
                : std::string("No Media Mounted");
    const std::vector<MediaDriveCandidate> mountableMediaDrives = scanMountableMediaDrives(options_.mediaRoot);
    const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
    const std::vector<std::string> lutPreviewOptions = discoverLutPreviewFiles(options_.mediaRoot);
    const AudioDeviceSnapshot audioDevices = detectAudioDevices();
    const std::string resolvedAudioInputDevice =
        resolveAudioDeviceSelection(uiSettings.audioInputDevice, audioDevices.inputOptions, false);
    const std::string resolvedAudioOutputDevice =
        resolveAudioDeviceSelection(uiSettings.audioOutputDevice, audioDevices.outputOptions, true);
    const NetworkSnapshot network = readNetworkSnapshot(options_.webPort);
    const DeviceSnapshot device = readDeviceSnapshot();
    const PowerSupplySnapshot power = secondaryRole() ? PowerSupplySnapshot() : readPowerSupplySnapshot();   // no INA219 read on the secondary
    const std::optional<double> cpuTempC = readCpuTemperatureC();
    const std::string currentTimeZone = currentTimeZoneId();
    const std::vector<std::string> &timeZones = availableTimeZones();
    const std::string localDateTimeValue = currentLocalDateTimeInputValue();
    const uint64_t localMillisecondsOfDay = currentLocalMillisecondsOfDay();
    const std::string fanMode = currentFanMode();

    bool mediaSpeedRunning = false;
    bool mediaSpeedCurrentUsedFio = false;
    bool mediaSpeedLastUsedFio = false;
    uint64_t mediaSpeedCurrentBytes = 0;
    uint64_t mediaSpeedLastBytes = 0;
    double mediaSpeedLastWriteSpeedMBps = 0.0;
    std::string mediaSpeedError;
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        mediaSpeedRunning = mediaSpeedTestRunning_;
        mediaSpeedCurrentUsedFio = mediaSpeedCurrentUsedFio_;
        mediaSpeedLastUsedFio = mediaSpeedLastUsedFio_;
        mediaSpeedCurrentBytes = mediaSpeedCurrentBytes_;
        mediaSpeedLastBytes = mediaSpeedLastBytes_;
        mediaSpeedLastWriteSpeedMBps = mediaSpeedLastWriteSpeedMBps_;
        mediaSpeedError = mediaSpeedError_;
    }

    // T47: the hold rule over the values this builder already read (a second read of the camera would wait on its mutex).
    playback::HoldSignals holdSignals;
    holdSignals.recording = camera_.isRecording() || soundRecording;
    holdSignals.soundRecording = soundRecording;
    holdSignals.timelapse = timelapseActive;
    holdSignals.writesPending = mediaWrite.pending;
    holdSignals.speedTest = mediaSpeedRunning;
    holdSignals.standby = cameraState == CameraState::Standby;
    holdSignals.mediaUsable = mediaSnap.mounted() || mediaGateBypassed();
    holdSignals.yieldReason = playbackYield().reasonIfActive(playbackNowMs());
    const std::string playbackHoldFromState = playback::holdName(playback::playbackHoldFor(holdSignals));

    std::optional<double> cpuUsagePercent;
    if (const auto cpuTicks = readCpuTicks()) {
        std::lock_guard<std::mutex> lock(telemetryMutex_);
        if (cpuSampleValid_) {
            const uint64_t idleDelta = cpuTicks->first - lastCpuIdleTicks_;
            const uint64_t totalDelta = cpuTicks->second - lastCpuTotalTicks_;
            if (totalDelta > 0) {
                cpuUsagePercent = std::clamp(
                    (1.0 - (static_cast<double>(idleDelta) / static_cast<double>(totalDelta))) * 100.0,
                    0.0,
                    100.0);
            }
        }
        lastCpuIdleTicks_ = cpuTicks->first;
        lastCpuTotalTicks_ = cpuTicks->second;
        cpuSampleValid_ = true;
    }

    // The card's write rate and temperature, when the media is NVMe (a CFexpress card in the hat, or an M.2 SSD). The
    // rate comes from the block layer's counter (a sysfs read). The temperature read is an NVMe admin command (the
    // drive's SMART log), so it runs at most every 10 s.
    std::optional<double> mediaWriteMBps;
    std::optional<double> mediaTempC;
    std::optional<double> mediaTempMaxC;
    std::optional<double> mediaTempCritC;
    std::string mediaCardLabel;
    if (const std::string controller = mediaMounted ? nvmeControllerOfDevice(mediaSnap.device) : std::string();
        !controller.empty()) {
        const auto now = std::chrono::steady_clock::now();
        const auto sectors = readBlockSectorsWritten(mediaSnap.device);
        std::lock_guard<std::mutex> lock(telemetryMutex_);
        if (mediaStatDevice_ != mediaSnap.device) {
            mediaStatDevice_ = mediaSnap.device;
            mediaStatValid_ = false;
            mediaWriteMBps_.reset();
            mediaTempAt_ = {};
        }
        if (sectors) {
            const double seconds = std::chrono::duration<double>(now - lastMediaStatAt_).count();
            if (!mediaStatValid_ || *sectors < lastMediaSectorsWritten_) {
                lastMediaSectorsWritten_ = *sectors;
                lastMediaStatAt_ = now;
                mediaStatValid_ = true;
            } else if (seconds >= 0.5) {
                mediaWriteMBps_ = static_cast<double>(*sectors - lastMediaSectorsWritten_) * 512.0 / 1e6 / seconds;
                lastMediaSectorsWritten_ = *sectors;
                lastMediaStatAt_ = now;
            }
        }
        if (mediaTempAt_ == std::chrono::steady_clock::time_point{} || now - mediaTempAt_ >= std::chrono::seconds(10)) {
            mediaTempAt_ = now;
            const std::filesystem::path hwmon = nvmeHwmonDirectory(controller);
            mediaTempC_ = hwmon.empty() ? std::nullopt : readMilliDegreesC(hwmon / "temp1_input");
            mediaTempMaxC_ = hwmon.empty() ? std::nullopt : readMilliDegreesC(hwmon / "temp1_max");
            mediaTempCritC_ = hwmon.empty() ? std::nullopt : readMilliDegreesC(hwmon / "temp1_crit");
            mediaCardLabel_ = loadCfeHatConfig().enabled ? "CFE" : "NVMe";
        }
        mediaWriteMBps = mediaWriteMBps_;
        mediaTempC = mediaTempC_;
        mediaTempMaxC = mediaTempMaxC_;
        mediaTempCritC = mediaTempCritC_;
        mediaCardLabel = mediaCardLabel_;
    }
    // The write bar is the rate against the last speed test on this media, when there is one.
    std::optional<double> mediaWritePercent;
    if (mediaWriteMBps && mediaSpeedLastWriteSpeedMBps > 0.0)
        mediaWritePercent = std::clamp(*mediaWriteMBps / mediaSpeedLastWriteSpeedMBps * 100.0, 0.0, 100.0);
    std::ostringstream mediaWriteLabel;
    if (mediaSpeedLastWriteSpeedMBps > 0.0)
        mediaWriteLabel << "Speed test " << std::llround(mediaSpeedLastWriteSpeedMBps) << " MB/s";
    else
        mediaWriteLabel << "To " << options_.mediaRoot;
    std::optional<double> mediaTempPercent;
    if (mediaTempC && mediaTempCritC && *mediaTempCritC > 0.0)
        mediaTempPercent = std::clamp(*mediaTempC / *mediaTempCritC * 100.0, 0.0, 100.0);
    const char *mediaTempLabel = !mediaTempC ? "Unavailable"
        : (!mediaTempMaxC || *mediaTempC < *mediaTempMaxC) ? "Normal"
        : (!mediaTempCritC || *mediaTempC < *mediaTempCritC) ? "Warm" : "Hot";

    std::error_code spaceEc;
    const std::filesystem::path existingMediaPath = mediaMounted
        ? nearestExistingPath(options_.mediaRoot)
        : std::filesystem::path();
    const auto mediaSpace = (!mediaMounted || existingMediaPath.empty())
        ? std::filesystem::space_info{}
        : std::filesystem::space(existingMediaPath, spaceEc);
    const uint64_t mediaFreeBytes = spaceEc ? 0 : mediaSpace.available;
    const uint64_t mediaTotalBytes = spaceEc ? 0 : mediaSpace.capacity;
    const uint64_t mediaUsedBytes = mediaTotalBytes > mediaFreeBytes ? (mediaTotalBytes - mediaFreeBytes) : 0;
    std::optional<double> mediaUsedPercent;
    if (mediaTotalBytes > 0) {
        mediaUsedPercent = std::clamp(
            (static_cast<double>(mediaUsedBytes) / static_cast<double>(mediaTotalBytes)) * 100.0,
            0.0,
            100.0);
    }

    uint64_t estimatedBytesPerSecond = estimatedRawBytesPerSecond(settings);
    bool secondCameraRecords = false;
    // Time left is one value for the rig (design 6.4): both Cores fill one card, so free space over the rates of the
    // cameras in record_cameras. With no cam1 configured this is today's one-camera figure.
    if (!secondaryRole() && cam1Client_.configured()) {
        const std::string cameras = recordCamerasNow(cam1Client_, uiSettings, camera_.isRecording());
        const uint64_t cam1Rate = cam1EstimatedBytesPerSecond(cam1Client_.snapshot().settings, settings);
        secondCameraRecords = cameras == "both" || cameras == "cam1";
        if (cameras == "both")
            estimatedBytesPerSecond += cam1Rate;
        else if (cameras == "cam1" && cam1Rate > 0)
            estimatedBytesPerSecond = cam1Rate;
    }
    std::optional<double> recordTimeLeftMinutes;
    if (estimatedBytesPerSecond > 0 && mediaFreeBytes > 0) {
        // Truncated to the tenth, so the JSON's one decimal never rounds up: the
        // touch UI shows whole minutes rounded down, and the WebUI does the same.
        recordTimeLeftMinutes = std::floor(
            static_cast<double>(mediaFreeBytes) /
            static_cast<double>(estimatedBytesPerSecond) /
            60.0 * 10.0) / 10.0;
    }
    std::optional<double> recordStillsLeft;
    if (mediaFreeBytes > 0) {
        const double estimatedStillFrameBytes =
            estimatedStillFrameSizeMiB(settings, sensorName) * 1024.0 * 1024.0;
        if (estimatedStillFrameBytes > 0.0)
            recordStillsLeft = std::floor(static_cast<double>(mediaFreeBytes) / estimatedStillFrameBytes);
    }

    // One camera: the bar is time left out of 2 hours. With the second camera in the take set, out of the whole
    // card's recording time in the current mode.
    std::optional<double> cardRecordMinutes;
    if (secondCameraRecords && estimatedBytesPerSecond > 0 && mediaTotalBytes > 0)
        cardRecordMinutes = static_cast<double>(mediaTotalBytes) / static_cast<double>(estimatedBytesPerSecond) / 60.0;
    std::optional<double> timeLeftPercent;
    if (recordTimeLeftMinutes.has_value() && !secondCameraRecords)
        timeLeftPercent = std::clamp((recordTimeLeftMinutes.value() / 120.0) * 100.0, 0.0, 100.0);
    else if (recordTimeLeftMinutes.has_value() && cardRecordMinutes.has_value() && cardRecordMinutes.value() > 0.0)
        timeLeftPercent = std::clamp((recordTimeLeftMinutes.value() / cardRecordMinutes.value()) * 100.0, 0.0, 100.0);

    std::optional<double> batteryPercent;
    if (power.capacityPercent.has_value()) {
        batteryPercent = power.capacityPercent.value();
    } else if (power.voltageV.has_value()) {
        batteryPercent = std::clamp(((power.voltageV.value() - 10.0) / 6.8) * 100.0, 0.0, 100.0);
    }

    std::optional<double> cpuTempPercent;
    if (cpuTempC.has_value())
        cpuTempPercent = std::clamp((cpuTempC.value() / 100.0) * 100.0, 0.0, 100.0);

    std::optional<double> powerPercent;
    if (power.powerW.has_value())
        powerPercent = std::clamp((power.powerW.value() / 15.0) * 100.0, 0.0, 100.0);

    std::ostringstream out;
    out << "{"
        << "\"state\":\"" << toString(cameraState) << "\""
        << ",\"standby\":" << (cameraState == CameraState::Standby ? "true" : "false")
        << ",\"standby_timeout_seconds\":" << uiSettings.standbyTimeoutSeconds
        << ",\"standby_usb_power_off\":" << (uiSettings.standbyUsbPowerOff ? "true" : "false")
        << ",\"standby_usb_powered_off\":" << (standbyUsbPoweredOff_.load() ? "true" : "false")
        << ",\"recording\":" << (recording ? "true" : "false")
        << ",\"recording_error\":\"" << escapeJson(camera_.recordingError()) << "\""
        << ",\"recording_has_dropped_frames\":" << (camera_.recordingHasDroppedFrames() ? "true" : "false")
        << ",\"recording_dropped_frames\":" << camera_.recordingDroppedFrames()
        << takeSlotMembers(camera_.takeSnapshot())
        << ",\"controls_errors\":" << controlsErrors_.load()
        << ",\"controls_warnings\":" << controlsWarnings_.load()
        << ",\"fps_phase_lock_active\":" << (phaseLockStatus.active ? "true" : "false")
        << ",\"fps_phase_lock_err_us\":" << jsonNumber(phaseLockStatus.errorUs, 1)
        << ",\"fps_phase_lock_dur_us\":" << phaseLockStatus.durationUs
        << ",\"fps_phase_lock_pushes\":" << phaseLockStatus.pushes
        << ",\"fps_phase_lock_saturated\":" << (phaseLockStatus.saturated ? "true" : "false")
        << ",\"fps_phase_lock_locked\":" << (phaseLockStatus.locked ? "true" : "false")
        << ",\"sound_recording\":" << (soundRecording ? "true" : "false")
        << ",\"audio_input_level\":" << webAudioInputLevel()
        << ",\"timelapse_active\":" << (timelapseActive ? "true" : "false")
        << ",\"timelapse_interval_seconds\":" << timelapseIntervalSeconds
        << ",\"timelapse_shot_count\":" << camera_.timelapseShotCount()
        << ",\"still_exposure_active\":" << (camera_.stillExposureStatus().active ? "true" : "false")
        << ",\"still_exposure_remaining_seconds\":" << camera_.stillExposureStatus().remainingSeconds
        << ",\"photo_write_error\":\"" << escapeJson(camera_.photoWriteError()) << "\""
        << ",\"media_writes_pending\":" << (mediaWrite.pending ? "true" : "false")
        << ",\"media_write_revision\":" << mediaWrite.revision
        << ",\"recording_elapsed_seconds\":" << jsonNumber(recordingElapsedSeconds(), 2)
        << ",\"timecode_local_ms_of_day\":" << localMillisecondsOfDay
        << ",\"backend_name\":\"Apertar-Core / libcamera\""
        << ",\"sensor\":\"" << escapeJson(sensorName) << "\""
        << "," << sensorBinningBody(sensorBinning)
        << ",\"sensor_mono\":" << (camera_.sensorMono() ? "true" : "false")
        << ",\"resolution\":\"" << settings.resolution.toString() << "\""
        << ",\"width\":" << settings.resolution.width
        << ",\"height\":" << settings.resolution.height
        << ",\"fps\":" << jsonNumber(settings.fps, 3)
        << ",\"conform_fps\":" << jsonNumber(settings.conformFps, 3)
        << ",\"iso\":" << settings.iso
        << ",\"iso_auto\":" << (settings.isoAuto ? "true" : "false")
        << ",\"iso_actual\":" << settings.isoMeasured
        << ",\"iso_max\":" << settings.isoMax
        << ",\"fps_max\":" << jsonNumber(settings.fpsMax, 3)
        << ",\"fps_take_max\":" << jsonNumber(settings.fpsTakeMax, 3)
        << ",\"ladder_active\":" << (settings.ladderActive ? "true" : "false")
        << ",\"ladder_resolution\":" << settings.ladderRung
        << ",\"ladder_enabled\":" << (settings.ladderEnabled ? "true" : "false")
        << ",\"ladder_override\":" << (settings.ladderOverride ? "true" : "false")
        << ",\"ladder_count\":" << settings.ladderCount
        << ",\"ladder_text\":\"" << escapeJson(settings.ladderText) << "\""
        << ",\"ladder_tops\":" << jsonNumberArray(settings.ladderTops)
        << ",\"resolution_options\":" << resolutionOptionsJson(settings.resolutionOptions)
        << ",\"raw_bit_depth_options\":" << bitDepthListJson(settings.rawBitDepthOptions)
        << ",\"limit_fps\":" << jsonNumber(settings.limitFps, 3)
        << ",\"limit_short_fps\":" << jsonNumber(settings.limitShortFps, 3)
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
        << ",\"wb_kelvin\":" << settings.whiteBalanceKelvin
        << ",\"wb_auto\":" << (settings.whiteBalanceAuto ? "true" : "false")
        << ",\"wb_auto_after_clear_hdr\":" << (settings.whiteBalanceAutoAfterClearHdr ? "true" : "false")
        << ",\"wb_available\":" << (settings.whiteBalanceAvailable ? "true" : "false")
        << ",\"timecode_mode\":\"" << toString(settings.timecodeMode) << "\""
        << ",\"wb_measured\":" << (settings.whiteBalanceMeasured.valid() ? "true" : "false")
        << ",\"wb_actual_kelvin\":" << settings.whiteBalanceMeasured.kelvin
        << ",\"wb_actual_red_gain\":" << settings.whiteBalanceMeasured.red
        << ",\"wb_actual_blue_gain\":" << settings.whiteBalanceMeasured.blue
        << ",\"recording_capabilities\":" << recordingCapabilitiesJson()
        << ",\"recording_format\":\"" << toString(settings.recordingFormat) << "\""
        << ",\"record_format\":\"" << toString(recordChoiceOf(settings).format) << "\""   // the Record format: a Dynamic resolution step may record in another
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
        << ",\"tuning_file_active\":\"" << escapeJson(camera_.activeTuningFile()) << "\""
        << ",\"clear_hdr\":" << (settings.clearHdr ? "true" : "false")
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
        << ",\"hdr_threshold_high\":" << settings.hdrThresholdHigh
        << ",\"hdr_threshold_low\":" << settings.hdrThresholdLow
        << ",\"hdr_blend\":" << settings.hdrBlend
        << ",\"hdr_gain_adder\":" << settings.hdrGainAdder
        << ",\"raw_bit_depth\":" << settings.rawBitDepth
        << ",\"h264_resolution\":\"" << (settings.h264Resolution.width > 0 && settings.h264Resolution.height > 0
                                             ? settings.h264Resolution.toString()
                                             : "match") << "\""
        << ",\"h264_width\":" << settings.h264Resolution.width
        << ",\"h264_height\":" << settings.h264Resolution.height
        << ",\"af_mode\":\"" << toString(settings.autofocusMode) << "\""
        << ",\"af_range\":\"" << toString(settings.autofocusRange) << "\""
        << ",\"af_speed\":\"" << toString(settings.autofocusSpeed) << "\""
        << ",\"af_window_x\":" << jsonNumber(settings.autofocusWindowX, 3)
        << ",\"af_window_y\":" << jsonNumber(settings.autofocusWindowY, 3)
        << ",\"af_window_w\":" << jsonNumber(settings.autofocusWindowWidth, 3)
        << ",\"af_window_h\":" << jsonNumber(settings.autofocusWindowHeight, 3)
        << ",\"media_mounted\":" << (mediaMounted ? "true" : "false")
        << ",\"media_state\":\"" << mediaSnap.stateName() << "\""
        << ",\"media_alive\":" << (mediaSnap.mounted() ? "true" : "false")
        << ",\"playback_hold\":\"" << playbackHoldFromState << "\""
        << ",\"media_device\":\"" << escapeJson(mediaSnap.device) << "\""
        << ",\"media_fstype\":\"" << escapeJson(mediaSnap.fstype) << "\""
        << ",\"media_class\":\"" << mediaClassName(mediaProf.mediaClass) << "\""
        << ",\"media_profile\":\"" << escapeJson(mediaProf.summary()) << "\""
        << ",\"recording_fault\":\"" << escapeJson(camera_.recordingFaultName()) << "\""
        << ",\"network_transport\":\"" << escapeJson(network.transport) << "\""
        << ",\"network_host\":\"" << escapeJson(network.hostLabel) << "\""
        << ",\"hotspot_ssid\":\"" << escapeJson(uiSettings.hotspotSsid) << "\""
        << ",\"web_port\":" << options_.webPort
        << ",\"remotes\":" << remotesJson()
        << ",\"lens\":" << lens_.summaryJson()
        << ",\"system\":{"
        << "\"cpu_usage_percent\":" << jsonNumberOrNull(cpuUsagePercent, 1)
        << ",\"cpu_usage_label\":\"" << std::thread::hardware_concurrency() << " cores active\""
        << ",\"cpu_temp_c\":" << jsonNumberOrNull(cpuTempC, 1)
        << ",\"cpu_temp_percent\":" << jsonNumberOrNull(cpuTempPercent, 1)
        << ",\"cpu_temp_label\":\""
        << (cpuTempC ? (*cpuTempC < 70.0 ? "Normal" : (*cpuTempC < 82.0 ? "Warm" : "Hot")) : "Unavailable")
        << "\""
        << ",\"power_draw_w\":" << jsonNumberOrNull(power.powerW, 1)
        << ",\"power_draw_percent\":" << jsonNumberOrNull(powerPercent, 1)
        << ",\"power_draw_label\":\"" << (power.powerW ? "System input" : "No power sensor") << "\""
        << ",\"battery_voltage_v\":" << jsonNumberOrNull(power.voltageV, 2)
        << ",\"battery_current_a\":" << jsonNumberOrNull(power.currentA, 2)
        << ",\"battery_percent\":" << jsonNumberOrNull(batteryPercent, 1)
        << ",\"battery_label\":\"" << (power.voltageV ? "Input rail" : "No battery sensor") << "\""
        << ",\"power_sensor_available\":"
        << ((power.voltageV.has_value() || power.powerW.has_value() || power.capacityPercent.has_value() || power.currentA.has_value()) ? "true" : "false")
        << ",\"media_free_bytes\":" << mediaFreeBytes
        << ",\"media_card_label\":\"" << escapeJson(mediaCardLabel) << "\""
        << ",\"media_write_mb_s\":" << jsonNumberOrNull(mediaWriteMBps, 1)
        << ",\"media_write_percent\":" << jsonNumberOrNull(mediaWritePercent, 1)
        << ",\"media_write_label\":\"" << escapeJson(mediaWriteLabel.str()) << "\""
        << ",\"media_temp_c\":" << jsonNumberOrNull(mediaTempC, 1)
        << ",\"media_temp_percent\":" << jsonNumberOrNull(mediaTempPercent, 1)
        << ",\"media_temp_label\":\"" << mediaTempLabel << "\""
        << mediaTrimStateJson()
        << ",\"sd_backup\":" << sdBackupStateJson()
        << ",\"media_trim_enabled\":" << (mediaTrimSetting_.load() ? "true" : "false")
        << ",\"media_trim_env_off\":" << (mediaTrimEnvOff() ? "true" : "false")
        << clipMergeStateJson()
        << "," << bufferMembers(bufferStatus.used, bufferStatus.capacity, bufferStatus.mode)
        << ",\"media_total_bytes\":" << mediaTotalBytes
        << ",\"media_used_percent\":" << jsonNumberOrNull(mediaUsedPercent, 1)
        << ",\"media_label\":\"" << escapeJson(mediaMounted ? options_.mediaRoot : "Mount /media/RAW to manage media") << "\""
        << ",\"media_drives\":" << jsonMediaDriveArray(mountableMediaDrives)
        << ",\"record_time_left_minutes\":" << jsonNumberOrNull(recordTimeLeftMinutes, 1)
        << ",\"record_stills_left\":" << jsonNumberOrNull(recordStillsLeft, 0)
        << ",\"time_left_percent\":" << jsonNumberOrNull(timeLeftPercent, 1)
        << ",\"time_left_label\":\"" << escapeJson(secondCameraRecords ? timeLeftEstimateLabel(settings, cardRecordMinutes)
                                                    : std::string("Current format estimate")) << "\""
        << ",\"time_zone\":\"" << escapeJson(currentTimeZone) << "\""
        << ",\"time_zone_options\":" << jsonStringArray(timeZones)
        << ",\"local_time_input\":\"" << escapeJson(localDateTimeValue) << "\""
        << ",\"fan_mode\":\"" << escapeJson(fanMode) << "\""
        << ",\"write_speed_running\":" << (mediaSpeedRunning ? "true" : "false")
        << ",\"write_speed_result_text\":\""
        << escapeJson(writeSpeedResultText(mediaMounted,
                                           mediaSpeedRunning,
                                           mediaSpeedError,
                                           mediaSpeedLastWriteSpeedMBps))
        << "\""
        << ",\"write_speed_detail_text\":\""
        << escapeJson(writeSpeedDetailText(mediaMounted,
                                           mediaSpeedRunning,
                                           mediaSpeedError,
                                           mediaSpeedCurrentBytes,
                                           mediaSpeedLastBytes,
                                           mediaSpeedCurrentUsedFio,
                                           mediaSpeedLastUsedFio,
                                           mediaSpeedLastWriteSpeedMBps))
        << "\""
        << ",\"write_speed_error\":\"" << escapeJson(mediaSpeedError) << "\""
        << "}"
        << ",\"capture\":{"
        << "\"codec\":\"" << (settings.recordingFormat == RecordingFormat::Cdng
                                 ? "CinemaDNG RAW"
                                 : (settings.recordingFormat == RecordingFormat::Prores ? "ProRes 422"
                                    : settings.recordingFormat == RecordingFormat::H264 ? "H.264"
                                    : "MLV RAW")) << "\""
        << ",\"sensor\":\"" << escapeJson(sensorName) << "\""
        << ",\"storage\":\"" << escapeJson(mediaTypeLabel) << "\""
#if APERTARCORE_HAS_JPEG
        << ",\"preview\":\"MJPEG preview\""
#else
        << ",\"preview\":\"Preview unavailable\""
#endif
        << ",\"network\":\"" << escapeJson(network.captureLabel) << "\""
        << "}"
        << ",\"ui\":{"
        << "\"timecode_mode\":\"" << escapeJson(uiSettings.timecodeMode) << "\""
        << ",\"file_timecode_separate\":" << (uiSettings.fileTimecodeSeparate ? "true" : "false")
        << ",\"focus_peaking_enabled\":" << (uiSettings.focusPeakingEnabled ? "true" : "false")
        << ",\"focus_peaking_threshold\":" << jsonNumber(uiSettings.focusPeakingThreshold, 2)
        << ",\"focus_peaking_color\":\"" << escapeJson(uiSettings.focusPeakingColor) << "\""
        << ",\"zebra_enabled\":" << (uiSettings.zebraEnabled ? "true" : "false")
        << ",\"zebra_threshold\":" << jsonNumber(uiSettings.zebraThreshold, 2)
        << ",\"anamorphic_desqueeze_enabled\":" << (uiSettings.anamorphicDesqueezeEnabled ? "true" : "false")
        << ",\"anamorphic_ratio\":\"" << escapeJson(uiSettings.anamorphicRatio) << "\""
        << ",\"false_color_enabled\":" << (uiSettings.falseColorEnabled ? "true" : "false")
        << ",\"false_color_mode\":" << uiSettings.falseColorMode
        << ",\"lut_preview_enabled\":" << (uiSettings.lutPreviewEnabled ? "true" : "false")
        << ",\"lut_preview_file\":\"" << escapeJson(uiSettings.lutPreviewFile) << "\""
        << ",\"lut_preview_options\":" << jsonStringArray(lutPreviewOptions)
        << ",\"guides_enabled\":" << (uiSettings.guidesEnabled ? "true" : "false")
        << ",\"guides_type\":\"" << escapeJson(uiSettings.guidesType) << "\""
        << ",\"guides_thickness\":" << uiSettings.guidesThickness
        << ",\"center_marker_enabled\":" << (uiSettings.centerMarkerEnabled ? "true" : "false")
        << ",\"center_marker_type\":\"" << escapeJson(uiSettings.centerMarkerType) << "\""
        << ",\"grayscale_enabled\":" << (uiSettings.grayscaleEnabled ? "true" : "false")
        << ",\"smpte_enabled\":" << (uiSettings.smpteEnabled ? "true" : "false")
        << ",\"external_monitor_enabled\":" << (uiSettings.externalMonitorEnabled ? "true" : "false")
        << ",\"external_monitor_mode\":\"" << escapeJson(uiSettings.externalMonitorMode) << "\""
        << "," << dualSensorUiStateJson(uiSettings)
        << ",\"external_monitor_info_overlay\":\"" << escapeJson(uiSettings.externalMonitorInfoOverlay) << "\""
        << ",\"external_monitor_orientation\":\"" << escapeJson(uiSettings.externalMonitorOrientation) << "\""
        << ",\"ui_orientation\":\"" << escapeJson(uiSettings.uiOrientation) << "\""
        << ",\"camera_controls_opacity\":" << jsonNumber(uiSettings.cameraControlsOpacity, 2)
        << ",\"camera_controls_mode\":\"" << escapeJson(uiSettings.cameraControlsMode) << "\""
        << ",\"date_time_overlay_enabled\":" << (uiSettings.dateTimeOverlayEnabled ? "true" : "false")
        << ",\"recording_frame_enabled\":" << (uiSettings.recordingFrameEnabled ? "true" : "false")
        << ",\"frame_buffer_bar_enabled\":" << (uiSettings.frameBufferBarEnabled ? "true" : "false")
        << ",\"recording_red_timecode_enabled\":" << (uiSettings.recordingRedTimecodeEnabled ? "true" : "false")
        << ",\"audio_recorded_outline_enabled\":" << (uiSettings.audioRecordedOutlineEnabled ? "true" : "false")
        << ",\"camera_view_tap_record_enabled\":" << (uiSettings.cameraViewTapRecordEnabled ? "true" : "false")
        << ",\"photo_mode_enabled\":" << (uiSettings.photoModeEnabled ? "true" : "false")
        << ",\"photo_long_exposure_enabled\":" << (uiSettings.photoLongExposureEnabled ? "true" : "false")
        << ",\"photo_bracketing_enabled\":" << (uiSettings.photoBracketingEnabled ? "true" : "false")
        << ",\"photo_bracketing_ev\":" << settings.bracketingEv
        << ",\"photo_timer\":\"" << escapeJson(uiSettings.photoTimer) << "\""
        << ",\"photo_burst\":\"" << escapeJson(uiSettings.photoBurst) << "\""
        << ",\"photo_format\":\"" << escapeJson(uiSettings.photoFormat) << "\""
        << ",\"photo_timelapse\":\"" << escapeJson(uiSettings.photoTimelapse) << "\""
        << ",\"sound_recorder_enabled\":" << (uiSettings.soundRecorderEnabled ? "true" : "false")
        << ",\"record_audio_enabled\":" << (uiSettings.recordAudioEnabled ? "true" : "false")
        << ",\"record_gyro_enabled\":" << (uiSettings.recordGyroEnabled ? "true" : "false")
        << ",\"live_audio_monitoring_enabled\":" << (uiSettings.liveAudioMonitoringEnabled ? "true" : "false")
        << ",\"audio_meter_enabled\":" << (uiSettings.audioMeterEnabled ? "true" : "false")
        << ",\"audio_input_device\":\"" << escapeJson(resolvedAudioInputDevice) << "\""
        << ",\"audio_output_device\":\"" << escapeJson(resolvedAudioOutputDevice) << "\""
        << ",\"audio_sample_format\":\"" << escapeJson(uiSettings.audioSampleFormat) << "\""
        << ",\"audio_sample_rate\":" << uiSettings.audioSampleRate
        << ",\"audio_channels\":\"" << escapeJson(uiSettings.audioChannels) << "\""
        << ",\"input_volume\":" << uiSettings.inputVolume
        << ",\"headphone_volume\":" << uiSettings.headphoneVolume
        << ",\"battery_type\":\"" << escapeJson(uiSettings.batteryType) << "\""
        << ",\"battery_capacity\":\"" << escapeJson(uiSettings.batteryCapacity) << "\""
        << ",\"custom_battery_wh\":" << uiSettings.customBatteryWh
        << ",\"custom_battery_full_voltage\":" << jsonNumber(uiSettings.customBatteryFullVoltage, 2)
        << ",\"custom_battery_empty_voltage\":" << jsonNumber(uiSettings.customBatteryEmptyVoltage, 2)
        << ",\"sleep_mode\":\"" << escapeJson(uiSettings.sleepMode) << "\""
        << ",\"favorites_order\":" << jsonStringArray(uiSettings.favoritesOrder)
        << "," << valueStepsJson(uiSettings, camera_.sensorName())
        << "}"
        << cam1StateMembers(cam1Client_, uiSettings, camera_.isRecording())   // beside ui (design 4.5)
        << ",\"audio\":{"
        << "\"input_devices\":" << jsonAudioDeviceOptions(audioDevices.inputOptions)
        << ",\"output_devices\":" << jsonAudioDeviceOptions(audioDevices.outputOptions)
        << ",\"has_input_devices\":" << (!audioDevices.inputOptions.empty() ? "true" : "false")
        << ",\"has_output_devices\":" << (!audioDevices.outputOptions.empty() ? "true" : "false")
        << "}"
        << "," << imuStatusBody(!secondaryRole())   // no live IMU sample on the secondary
        << ",\"device\":{"
        << "\"pi_model\":\"" << escapeJson(device.piModel) << "\""
        << ",\"serial_number\":\"" << escapeJson(device.serialNumber) << "\""
        << ",\"os_version\":\"" << escapeJson(device.osVersion) << "\""
        << ",\"kernel_version\":\"" << escapeJson(device.kernelVersion) << "\""
        << ",\"uptime_text\":\"" << escapeJson(device.uptimeText) << "\""
        << ",\"ip_address\":\"" << escapeJson(network.ipAddress) << "\""
        << ",\"hostname\":\"" << escapeJson(device.hostname) << "\""
        << ",\"ram_total_text\":\"" << escapeJson(device.ramTotalText) << "\""
        << ",\"ram_available_text\":\"" << escapeJson(device.ramAvailableText) << "\""
        << ",\"ram_used_text\":\"" << escapeJson(device.ramUsedText) << "\""
        << ",\"system_storage_total_text\":\"" << escapeJson(device.systemStorageTotalText) << "\""
        << ",\"system_storage_free_text\":\"" << escapeJson(device.systemStorageFreeText) << "\""
        << ",\"system_storage_mount_point\":\"" << escapeJson(device.systemStorageMountPoint) << "\""
        << "}"
        << "}";
    return out.str();
}

void ApertarCoreApp::updateWebPreviewRegistration(const PreviewFrameDescriptor &frame)
{
#if !APERTARCORE_HAS_JPEG
    (void)frame;
#else
    if (frame.fd < 0 || frame.width == 0 || frame.height == 0)
        return;

    const int planeCount = std::max(0, std::min(frame.planeCount, 3));
    size_t mappingLength = frame.size;
    for (int i = 0; i < planeCount; ++i) {
        const size_t planeEnd =
            static_cast<size_t>(frame.planeOffsets[i]) + static_cast<size_t>(frame.planeLengths[i]);
        mappingLength = std::max(mappingLength, planeEnd);
    }
    if (mappingLength == 0)
        return;

    void *mapping = ::mmap(nullptr, mappingLength, PROT_READ, MAP_SHARED, frame.fd, 0);
    if (mapping == MAP_FAILED)
        return;

    WebPreviewSlotMapping slot;
    slot.mapping = mapping;
    slot.mappingLength = mappingLength;
    slot.data = static_cast<uint8_t *>(mapping);
    slot.width = frame.width;
    slot.height = frame.height;
    slot.stride = frame.stride;
    slot.planeCount = planeCount;
    for (int i = 0; i < planeCount; ++i) {
        slot.planeOffsets[i] = frame.planeOffsets[i];
        slot.planePitches[i] = frame.planePitches[i];
        slot.planeLengths[i] = frame.planeLengths[i];
    }

    std::lock_guard<std::mutex> lock(mjpegMutex_);
    auto existing = webPreviewSlots_.find(frame.slotIndex);
    if (existing != webPreviewSlots_.end()) {
        if (existing->second.mapping && existing->second.mappingLength > 0)
            ::munmap(existing->second.mapping, existing->second.mappingLength);
        webPreviewSlots_.erase(existing);
    }
    webPreviewSlots_[frame.slotIndex] = slot;
#endif
}

void ApertarCoreApp::captureWebPreviewFrame(const PreviewFrameDescriptor &frame)
{
#if !APERTARCORE_HAS_JPEG
    (void)frame;
#else
    if (mjpegClientCount_.load(std::memory_order_relaxed) == 0)
        return;

    // This runs on libcamera's completion thread. Camera stop/reconfigure holds
    // the control mutex while waiting for that thread, so never query it here
    // (rawTakeActive reads one atomic).
    const double maxFps = camera_.rawTakeActive() ? webPreviewRecordingFps() : kWebPreviewMaxFps;
    if (maxFps <= 0.0)
        return;
    const auto minInterval = std::chrono::microseconds(
        static_cast<int64_t>(1'000'000.0 / maxFps));
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mjpegMutex_);
        if (lastWebPreviewCaptureAt_.time_since_epoch().count() != 0 &&
            (now - lastWebPreviewCaptureAt_) < minInterval) {
            return;
        }
        lastWebPreviewCaptureAt_ = now;
    }

    std::vector<uint8_t> yuv;
    uint32_t targetWidth = 0;
    uint32_t targetHeight = 0;
    uint64_t frameId = frame.frameId;
    int64_t timestampUs = frame.timestampUs;

    {
        std::lock_guard<std::mutex> lock(mjpegMutex_);
        const auto slotIt = webPreviewSlots_.find(frame.slotIndex);
        if (slotIt == webPreviewSlots_.end())
            return;

        const WebPreviewSlotMapping &slot = slotIt->second;
        if (!slot.data || slot.planeCount < 3)
            return;

        const uint32_t sourceWidth = frame.width ? frame.width : slot.width;
        const uint32_t sourceHeight = frame.height ? frame.height : slot.height;
        if (sourceWidth == 0 || sourceHeight == 0)
            return;

        std::tie(targetWidth, targetHeight) = scaledWebPreviewSize(sourceWidth, sourceHeight);
        if (targetWidth == 0 || targetHeight == 0)
            return;

        const uint8_t *yPlane = slot.data + slot.planeOffsets[0];
        const uint8_t *uPlane = slot.data + slot.planeOffsets[1];
        const uint8_t *vPlane = slot.data + slot.planeOffsets[2];
        const uint32_t yPitch = slot.planePitches[0] ? slot.planePitches[0] : sourceWidth;
        const uint32_t uPitch = slot.planePitches[1] ? slot.planePitches[1] : std::max(1u, sourceWidth / 2);
        const uint32_t vPitch = slot.planePitches[2] ? slot.planePitches[2] : std::max(1u, sourceWidth / 2);

        const uint32_t yStrideOut = targetWidth;
        const uint32_t uvStrideOut = std::max(1u, targetWidth / 2);
        const uint32_t yPlaneBytes = yStrideOut * targetHeight;
        const uint32_t uvPlaneHeight = std::max(1u, targetHeight / 2);
        const uint32_t uvPlaneBytes = uvStrideOut * uvPlaneHeight;
        const uint32_t sourceChromaWidth = std::max(1u, sourceWidth / 2);
        const uint32_t sourceChromaHeight = std::max(1u, sourceHeight / 2);

        if (pendingMjpegFrame_.has_value()) {
            yuv = std::move(pendingMjpegFrame_->yuv);
            pendingMjpegFrame_.reset();
        } else if (!recycledMjpegYuv_.empty()) {
            yuv = std::move(recycledMjpegYuv_);
        }
        yuv.resize(static_cast<size_t>(yPlaneBytes) + static_cast<size_t>(uvPlaneBytes) * 2u);
        uint8_t *yOut = yuv.data();
        uint8_t *uOut = yuv.data() + yPlaneBytes;
        uint8_t *vOut = yuv.data() + yPlaneBytes + uvPlaneBytes;

        downsampleNearestPlane(yPlane, sourceWidth, sourceHeight, yPitch,
                               yOut, targetWidth, targetHeight, yStrideOut);
        downsampleNearestPlane(uPlane, sourceChromaWidth, sourceChromaHeight, uPitch,
                               uOut, uvStrideOut, uvPlaneHeight, uvStrideOut);
        downsampleNearestPlane(vPlane, sourceChromaWidth, sourceChromaHeight, vPitch,
                               vOut, uvStrideOut, uvPlaneHeight, uvStrideOut);

        PendingWebPreviewFrame pending;
        pending.width = targetWidth;
        pending.height = targetHeight;
        pending.frameId = frameId;
        pending.timestampUs = timestampUs;
        pending.planeOffsets[0] = 0;
        pending.planeStrides[0] = yStrideOut;
        pending.planeOffsets[1] = yPlaneBytes;
        pending.planeStrides[1] = uvStrideOut;
        pending.planeOffsets[2] = yPlaneBytes + uvPlaneBytes;
        pending.planeStrides[2] = uvStrideOut;
        pending.yuv = std::move(yuv);
        pendingMjpegFrame_ = std::move(pending);
    }

    mjpegCv_.notify_one();
#endif
}

void ApertarCoreApp::runMjpegEncoder()
{
#if !APERTARCORE_HAS_JPEG
    return;
#else
    std::vector<uint8_t> jpegBytes;
    std::unique_lock<std::mutex> lock(mjpegMutex_);
    while (true) {
        mjpegCv_.wait(lock, [this]() {
            return !mjpegEncoderRunning_ || pendingMjpegFrame_.has_value();
        });

        if (!mjpegEncoderRunning_ && !pendingMjpegFrame_.has_value())
            break;
        if (!pendingMjpegFrame_.has_value())
            continue;

        PendingWebPreviewFrame frame = std::move(*pendingMjpegFrame_);
        pendingMjpegFrame_.reset();

        lock.unlock();
        const bool encoded = encodeYuv420ToJpeg(
            frame.yuv.data(),
            frame.width,
            frame.height,
            frame.planeOffsets,
            frame.planeStrides,
            kWebPreviewJpegQuality,
            &jpegBytes);
        lock.lock();

        if (recycledMjpegYuv_.capacity() < frame.yuv.capacity())
            recycledMjpegYuv_ = std::move(frame.yuv);

        if (!encoded)
            continue;

        latestMjpegFrame_.swap(jpegBytes);
        ++latestMjpegGeneration_;
        mjpegCv_.notify_all();
    }
#endif
}

void ApertarCoreApp::stopMjpegEncoder()
{
    {
        std::lock_guard<std::mutex> lock(mjpegMutex_);
        mjpegEncoderRunning_ = false;
    }
    mjpegCv_.notify_all();

    if (mjpegThread_.joinable())
        mjpegThread_.join();

    std::lock_guard<std::mutex> lock(mjpegMutex_);
    pendingMjpegFrame_.reset();
    latestMjpegFrame_.clear();
    lastWebPreviewCaptureAt_ = {};
    for (auto &[slotIndex, slot] : webPreviewSlots_) {
        (void)slotIndex;
        if (slot.mapping && slot.mappingLength > 0)
            ::munmap(slot.mapping, slot.mappingLength);
        closeFdIfOpen(&slot.fd);
    }
    webPreviewSlots_.clear();
}

void ApertarCoreApp::streamMjpeg(int clientFd)
{
#if !APERTARCORE_HAS_JPEG
    (void)clientFd;
#else
    mjpegClientCount_.fetch_add(1, std::memory_order_relaxed);
    struct ViewerGuard {
        std::atomic<uint32_t> &count;
        ~ViewerGuard() { count.fetch_sub(1, std::memory_order_relaxed); }
    } viewerGuard{mjpegClientCount_};

    uint64_t seenGeneration = 0;
    while (running_.load(std::memory_order_relaxed)) {
        std::vector<uint8_t> jpegBytes;
        {
            std::unique_lock<std::mutex> lock(mjpegMutex_);
            mjpegCv_.wait_for(lock, std::chrono::seconds(1), [this, seenGeneration]() mutable {
                return !mjpegEncoderRunning_ || latestMjpegGeneration_ != seenGeneration;
            });

            if (!mjpegEncoderRunning_)
                break;
            if (latestMjpegGeneration_ == seenGeneration)
                continue;

            seenGeneration = latestMjpegGeneration_;
            jpegBytes = latestMjpegFrame_;
        }

        if (jpegBytes.empty())
            continue;

        std::ostringstream header;
        header << "--frame\r\n"
               << "Content-Type: image/jpeg\r\n"
               << "Content-Length: " << jpegBytes.size() << "\r\n\r\n";
        const std::string headerText = header.str();
        static constexpr char kPartTerminator[] = "\r\n";
        if (!sendAllBytes(clientFd, headerText.data(), headerText.size()) ||
            !sendAllBytes(clientFd, jpegBytes.data(), jpegBytes.size()) ||
            !sendAllBytes(clientFd, kPartTerminator, sizeof(kPartTerminator) - 1)) {
            break;
        }
    }

#endif
}

void ApertarCoreApp::syncRecordingTracking(bool active)
{
    std::lock_guard<std::mutex> lock(telemetryMutex_);
    if (!active) {
        recordingStartKnown_ = false;
        return;
    }

    recordingStartedAt_ = std::chrono::steady_clock::now();
    recordingStartKnown_ = true;
}

double ApertarCoreApp::recordingElapsedSeconds() const
{
    std::lock_guard<std::mutex> lock(telemetryMutex_);
    if (!recordingStartKnown_)
        return 0.0;

    const auto elapsed = std::chrono::steady_clock::now() - recordingStartedAt_;
    return std::chrono::duration<double>(elapsed).count();
}

bool ApertarCoreApp::soundRecordingActive() const
{
    return soundRecordingActive_.load(std::memory_order_relaxed);
}

bool ApertarCoreApp::startSoundRecording(AudioRecordingOptions audioOptions, std::string *errorMessage)
{
    if (soundRecordingActive()) {
        if (errorMessage)
            *errorMessage = "Sound recorder is already running.";
        return false;
    }

    if (camera_.isRecording() || camera_.timelapseActive()) {
        if (errorMessage)
            *errorMessage = "Stop camera recording or timelapse before starting Sound Recorder.";
        return false;
    }

    if (!isMountedPath(options_.mediaRoot)) {
        if (errorMessage)
            *errorMessage = "Sound Recorder needs mounted media.";
        return false;
    }

    if (audioOptions.inputDevice.empty()) {
        if (errorMessage)
            *errorMessage = "Sound Recorder requires an audio input device.";
        return false;
    }

    audioOptions.enabled = true;
    const CaptureSettings settings = camera_.settings();
    audioOptions.fps = settings.fps;
    audioOptions.timecodeMode = settings.timecodeMode;

    std::filesystem::path folder;
    try {
        folder = allocateSoundRecordingFolder(options_.mediaRoot);
    } catch (const std::exception &e) {
        if (errorMessage)
            *errorMessage = e.what();
        return false;
    }

    std::string audioError;
    if (!soundRecorder_.start(
            folder,
            audioOptions,
            [this](int level) {
                const int clamped = std::clamp(level, 0, 100);
                soundInputLevel_.store(clamped, std::memory_order_relaxed);
                publishEvent("{\"event\":\"audio_level\",\"input_level\":" + std::to_string(clamped) + "}");
            },
            &audioError)) {
        if (errorMessage)
            *errorMessage = audioError.empty() ? "Could not start Sound Recorder." : audioError;
        return false;
    }

    soundRecordingFolder_ = folder.string();
    soundRecordingActive_.store(true, std::memory_order_relaxed);
    syncRecordingTracking(true);
    publishEvent("{\"event\":\"recording\",\"active\":true,\"sound_only\":true,\"folder\":\"" +
                 escapeJson(soundRecordingFolder_) + "\"}");
    return true;
}

void ApertarCoreApp::stopSoundRecording()
{
    if (!soundRecordingActive_.exchange(false, std::memory_order_relaxed))
        return;

    soundRecorder_.stop();
    syncRecordingTracking(false);
    publishEvent("{\"event\":\"recording\",\"active\":false,\"sound_only\":true}");
    soundRecordingFolder_.clear();
}

std::string normalizeHardwareAnalogTarget(std::string target)
{
    return hardware::actions::canonicalAnalogTarget(target);
}

size_t analogPresetIndex(double normalized, size_t count)
{
    if (count <= 1)
        return 0;
    normalized = std::clamp(normalized, 0.0, 1.0);
    return std::min(count - 1, static_cast<size_t>(std::llround(normalized * static_cast<double>(count - 1))));
}

double analogMappedValue(const GroveAnalogInput::AnalogEvent &event,
                         double fallbackMin,
                         double fallbackMax,
                         double fallbackStep)
{
    const double minimum = std::isfinite(event.minValue) ? event.minValue : fallbackMin;
    const double maximum = std::isfinite(event.maxValue) ? event.maxValue : fallbackMax;
    const double low = std::min(minimum, maximum);
    const double high = std::max(minimum, maximum);
    double value = low + std::clamp(event.normalized, 0.0, 1.0) * (high - low);
    const double step = std::isfinite(event.step) && event.step > 0.0 ? event.step : fallbackStep;
    if (step > 0.0)
        value = std::round(value / step) * step;
    return std::clamp(value, low, high);
}

std::string ApertarCoreApp::lensBody()
{
    return "\"lens\":{" + hardware::cef168::statusJson(lens_.read(true), toString(camera_.settings().autofocusMode)) +
           ",\"boot_note\":" + (lensBootNote_.empty() ? std::string("null") : bootconf::jsonString(lensBootNote_)) + "}";
}

// The Pinefeat lens node. With cef168.ko installed for the running kernel (the imx477 driver package 0.0.3), each active
// imx477, imx585 or imx283 line in config.txt whose installed overlay has the cef168 parameter gets ,cef168 at start; it
// takes effect at the next reboot. The cef168 driver registers its subdevice without talking to the board, so the sensor starts with or without an
// adapter on the bus. [lens] auto_overlay=false leaves config.txt as it is.
void ApertarCoreApp::ensureLensNode()
{
    if (!hardware::cef168::loadStepSettings().autoOverlay)
        return;
    struct utsname host {};
    if (::uname(&host) != 0)
        return;
    bool driver = false;
    std::error_code ec;
    const std::filesystem::path updates = std::filesystem::path("/lib/modules") / host.release / "updates";
    for (std::filesystem::recursive_directory_iterator it(updates, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().rfind("cef168.ko", 0) == 0) {
            driver = true;
            break;
        }
    }
    const std::filesystem::path path = bootConfigPath();
    std::set<std::string> overlays;   // the installed sensor overlays that have the cef168 lens node
    for (const std::string &name : bootconf::cef168Sensors())
        if (readTextFileRaw(path.parent_path() / "overlays" / (name + ".dtbo")).find("pinefeat,cef168") != std::string::npos)
            overlays.insert(name);
    if (!driver || overlays.empty())
        return;
    const std::string text = readTextFileRaw(path);
    if (text.empty())
        return;
    const bootconf::LensNodeEdit edit = bootconf::withCef168(text, bootConfigFacts().board, overlays);
    if (edit.lines.empty())
        return;
    std::string where = edit.lines.size() == 1 ? "line " : "lines ";
    for (size_t i = 0; i < edit.lines.size(); ++i)
        where += (i ? ", " : "") + std::to_string(edit.lines[i]);
    std::string error;
    std::string how;
    if (writeBootConfigText(edit.text, &error, &how)) {
        std::cerr << "ApertarCore lens: added cef168 to the sensor overlay in " << path.string() << " (" << where << ", via "
                  << how << "); takes effect at the next reboot\n";
        lensBootNote_ = "config.txt " + where + " now loads the lens driver (cef168). Reboot to use the adapter.";
    } else {
        std::cerr << "ApertarCore lens: could not add cef168 to " << path.string() << ": " << error << "\n";
        lensBootNote_ = "Add ,cef168 to the sensor overlay in config.txt (" + where + ") and reboot. " + error;
    }
}

// set_lens: the lens library and the settings first, then at most one move of the lens, then the lens as get_lens shows it.
// Every field works the same over the socket, the WebUI's /api/command and a hardware input (all reach handleCommand).
std::string ApertarCoreApp::handleSetLens(const ControlCommand &command)
{
    namespace lensns = hardware::cef168;
    std::vector<std::pair<std::string, std::string>> steps;   // [lens] in apertar-hardware.conf: global
    std::vector<std::function<std::string(lensns::Library &, const std::string &)>> edits;   // lenses.conf, all or nothing

    for (const char *key : {"aperture_min", "aperture_max"}) {
        const auto value = command.number(key);
        if (!value) continue;
        if (*value != 0.0 && (*value < lensns::kApertureLowest || *value > lensns::kApertureHighest))
            return errorReply(command.id, std::string(key) + " is an f-number from 0.5 to 128 (0 clears it).");
        const bool minimum = std::string(key) == "aperture_min";
        const double number = *value;
        edits.push_back([minimum, number](lensns::Library &library, const std::string &) -> std::string {
            (minimum ? library.working.apertureMin : library.working.apertureMax) = number;
            const double low = library.working.apertureMin, high = library.working.apertureMax;
            if (low > 0.0 && high > 0.0 && low > high)
                return "aperture_min is the widest f-number, so it cannot be above aperture_max.";
            return {};
        });
    }
    if (const auto value = command.number("focus_step_percent")) {
        if (!(*value > 0.0 && *value <= 100.0))
            return errorReply(command.id, "focus_step_percent is 0.1 to 100.");
        steps.emplace_back("focus_step_percent", compactNumber(*value));
    }
    if (const auto value = command.number("iris_step_thirds")) {
        if (!(*value >= 1.0 && *value <= 9.0))
            return errorReply(command.id, "iris_step_thirds is 1 to 9.");
        steps.emplace_back("iris_step_thirds", std::to_string(std::llround(*value)));
    }
    if (const auto device = command.string("serial_device")) {   // "" turns the serial port off
        if (device->size() > 128 || device->find_first_of("\r\n=#") != std::string::npos ||
            (!device->empty() && device->rfind("/dev/", 0) != 0))
            return errorReply(command.id, "serial_device is a path under /dev (for example /dev/ttyAMA0), or empty for off.");
        steps.emplace_back("serial_device", *device);
    }
    if (const auto flag = command.string("ui_focus_distance")) {
        if (*flag != "true" && *flag != "false" && *flag != "1" && *flag != "0" && *flag != "on" && *flag != "off")
            return errorReply(command.id, "ui_focus_distance is true or false.");
        steps.emplace_back("ui_focus_distance", (*flag == "true" || *flag == "1" || *flag == "on") ? "true" : "false");
    }
    if (const auto flag = command.string("ui_focus_distance_mean")) {
        if (*flag != "true" && *flag != "false" && *flag != "1" && *flag != "0" && *flag != "on" && *flag != "off")
            return errorReply(command.id, "ui_focus_distance_mean is true or false.");
        steps.emplace_back("ui_focus_distance_mean", (*flag == "true" || *flag == "1" || *flag == "on") ? "true" : "false");
    }

    // Library: select, delete, name, then the saves, in that order. "select" with an empty value means no lens.
    if (const auto key = command.string("select"))
        edits.insert(edits.begin(), [key](lensns::Library &library, const std::string &now) { return lensns::select(library, *key, now); });
    if (const auto key = command.string("delete"))
        edits.push_back([key](lensns::Library &library, const std::string &) { return lensns::remove(library, *key); });
    if (const auto name = command.string("name"))
        edits.push_back([name](lensns::Library &library, const std::string &) -> std::string {
            library.working.name = lensns::cleanName(*name);
            return {};
        });
    if (const auto name = command.string("save_as"))
        edits.push_back([name](lensns::Library &library, const std::string &now) { return lensns::saveAs(library, *name, now); });
    const std::string saveOver = command.string("save_over").value_or("");
    if (saveOver == "true" || saveOver == "1" || saveOver == "on")
        edits.push_back([](lensns::Library &library, const std::string &now) { return lensns::saveOver(library, now); });
    if (!edits.empty()) {
        const std::string error = lens_.modify([&](lensns::Library &library, const std::string &now) -> std::string {
            for (const auto &edit : edits)
                if (const std::string problem = edit(library, now); !problem.empty())
                    return problem;
            return {};
        });
        if (!error.empty())
            return errorReply(command.id, error);
    }
    if (!steps.empty())
        if (const std::string error = lensns::saveStepSettings(steps); !error.empty())
            return errorReply(command.id, error);

    const std::string calibrate = command.string("calibrate").value_or("");
    if (calibrate == "true" || calibrate == "1" || calibrate == "on") {
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive())
            return errorReply(command.id, "Stop recording before calibrating the lens.");
        if (const std::string error = lens_.calibrate(); !error.empty())   // returns at once; get_lens follows the run
            return errorReply(command.id, error);
    }
    // autofocus=once: one libcamera autofocus scan, then the lens holds (the lens_autofocus action, the Lens panel's Focus once).
    if (const auto autofocus = command.string("autofocus")) {
        if (*autofocus != "once")
            return errorReply(command.id, "autofocus takes the value once.");
        if (!camera_.autofocusOnce())
            return errorReply(command.id, camera_.lastError());
    }

    const lensns::Settings settings = lens_.settings();
    const auto focus = command.number("focus");
    const auto focusStep = command.number("focus_step");
    if (focus || focusStep) {
        const lensns::Status status = lens_.read(false);
        if (!status.data)
            return errorReply(command.id, status.present ? status.error : "No Pinefeat CEF168 lens controller found.");
        int position = 0;
        if (focus) {
            // The working lens's range from Core's own run, else the board's when valid.
            const auto range = lensns::statusFocusRange(status);
            const int low = range ? range->first : 0;
            const int high = range ? range->second : 65535;
            position = static_cast<int>(std::clamp<long long>(std::llround(*focus), low, high));
        } else {
            const auto range = lensns::statusFocusRange(status);
            if (!range)
                return errorReply(command.id, "The lens has no focus range yet: calibrate it first.");
            position = lensns::stepFocus(status.data->focusCurrent, range->first, range->second,
                                         static_cast<int>(std::clamp(std::llround(*focusStep), -100LL, 100LL)),
                                         settings.focusStepPercent);
        }
        if (const std::string error = lens_.setFocus(position); !error.empty())
            return errorReply(command.id, error);
    }

    const auto iris = command.number("iris");
    const auto irisStep = command.number("iris_step");
    if (iris || irisStep) {
        double fNumber = 0.0;
        if (iris) {
            if (lensns::irisControlValue(*iris) < 0)
                return errorReply(command.id, "iris is an f-number from 0.5 to 128.");
            fNumber = lensns::apertureRange(settings) ? lensns::clampIris(*iris, settings) : lensns::roundF(*iris);
        } else {
            const auto current = lens_.iris();
            fNumber = lensns::stepIris(current ? current : (settings.iris > 0.0 ? std::optional<double>(settings.iris) : std::nullopt),
                                       static_cast<int>(std::clamp(std::llround(*irisStep), -31LL, 31LL)), settings);
        }
        if (const std::string error = lens_.setIris(fNumber); !error.empty())   // also remembers it in the library
            return errorReply(command.id, error);
    }

    if (const auto control = command.string("control")) {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_lens control needs value.");
        if (const std::string error = lens_.setControl(*control, std::llround(*value)); !error.empty())
            return errorReply(command.id, error);
    }
    publishEvent("{\"event\":\"lens\"}");   // a client that shows the lens asks get_lens again
    return okReply(command.id, lensBody());
}

std::string ApertarCoreApp::dispatchHardwareInputCommand(ControlCommand command)
{
    abortSafetyStopFlushForRecord(command.name);   // before hardwareActionMutex_: the safety-stop thread holds it while draining
    std::lock_guard<std::mutex> lock(hardwareActionMutex_);
    command.id = -1;
    const std::string reply = handleCommand(command);
    if (reply.find("\"ok\":false") != std::string::npos)
        std::cerr << "Hardware input action failed: " << reply << "\n";
    return reply;
}

std::string ApertarCoreApp::toggleSharedUiBoolAction(const std::string &action,
                                                     const std::string &commandName,
                                                     bool currentValue)
{
    ControlCommand command;
    command.name = commandName;
    command.fields["enabled"] = currentValue ? "false" : "true";
    const std::string reply = dispatchHardwareInputCommand(std::move(command));
    publishEvent("{\"event\":\"hardware_action\",\"action\":\"" + escapeJson(action) + "\"}");
    return reply;
}

void ApertarCoreApp::handleHardwareAnalogInput(const GroveAnalogInput::AnalogEvent &event)
{
    if (!running_.load(std::memory_order_relaxed) || event.target.empty())
        return;

    std::lock_guard<std::mutex> sequenceLock(hardwareInputSequenceMutex_);

    auto dispatch = [this](std::string commandName,
                           std::map<std::string, std::string> fields = {}) {
        ControlCommand command;
        command.name = std::move(commandName);
        command.fields = std::move(fields);
        return dispatchHardwareInputCommand(std::move(command));
    };

    const std::string target = normalizeHardwareAnalogTarget(event.target);
    const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
    const CaptureSettings cameraSettings = camera_.settings();

    if (target == "iso") {
        const std::vector<double> options = pcfIsoOptions(uiSettings.isoSteps, cameraSettings.isoMax);
        const uint32_t iso = static_cast<uint32_t>(uiSettings.isoFree
            ? std::llround(analogMappedValue(event, options.front(), options.back(), uiSettings.isoFreeIncrement))
            : options[analogPresetIndex(event.normalized, options.size())]);
        if (!cameraSettings.isoAuto && cameraSettings.iso == iso)
            return;
        dispatch("set_iso", { { "value", std::to_string(iso) } });
        return;
    }

    if (target == "fps") {
        const std::vector<double> options = availablePcfFpsOptions(cameraSettings, camera_.sensorName(), uiSettings.fpsSteps);
        const double fps = uiSettings.fpsFree
            ? analogMappedValue(event, options.front(), options.back(), uiSettings.fpsFreeIncrement)
            : options[analogPresetIndex(event.normalized, options.size())];
        if (std::abs(cameraSettings.fps - fps) < 0.001)
            return;
        dispatch("set_fps", { { "value", compactNumber(fps) } });
        return;
    }

    if (target == "resolution") {
        if (cameraSettings.ladderActive)    // T34: the ladder picks the resolution; no refusal spam
            return;
        const std::vector<Resolution> options = availablePcfResolutionOptions(camera_.sensorName(), cameraSettings);
        const size_t index = analogPresetIndex(event.normalized, options.size());
        const Resolution resolution = options[index];
        if (sameResolution(cameraSettings.resolution, resolution))
            return;
        dispatch("set_resolution", {
            { "width", std::to_string(resolution.width) },
            { "height", std::to_string(resolution.height) },
        });
        return;
    }

    if (target == "wb") {
        uint32_t kelvin = 0;
        const std::vector<double> options = pcfWhiteBalanceOptions(uiSettings.wbSteps);
        if (event.usePresets && uiSettings.wbFree) {
            kelvin = static_cast<uint32_t>(std::llround(
                analogMappedValue(event, options.front(), options.back(), uiSettings.wbFreeIncrement)));
        } else if (event.usePresets) {
            kelvin = static_cast<uint32_t>(options[analogPresetIndex(event.normalized, options.size())]);
        } else {
            kelvin = static_cast<uint32_t>(std::llround(analogMappedValue(event, 2500.0, 8000.0, 50.0)));
        }
        kelvin = std::clamp<uint32_t>(kelvin, 2500, 8000);
        if (cameraSettings.whiteBalanceKelvin == kelvin)
            return;
        dispatch("set_wb", { { "kelvin", std::to_string(kelvin) } });
        return;
    }

    if (target == "shutter") {
        const bool useShutterSpeed = uiSettings.photoModeEnabled || camera_.timelapseActive();
        const std::vector<double> options = useShutterSpeed
            ? pcfShutterSpeedDenominatorOptions(cameraSettings.photoModeEnabled && cameraSettings.longExposureEnabled,
                                                cameraSettings.timelapseExposureLimitUs)
            : pcfShutterAngleOptions(uiSettings.shutterAngleSteps, cameraSettings.fps,
                                     uiSettings.flickerFreeShutterAngles ? uiSettings.mainsHz : 0);
        const double selected = !useShutterSpeed && uiSettings.shutterAngleFree
            ? analogMappedValue(event, options.front(), options.back(), uiSettings.shutterAngleFreeIncrement)
            : options[analogPresetIndex(event.normalized, options.size())];
        const uint32_t shutterUs = useShutterSpeed
            ? static_cast<uint32_t>(std::max(1.0, std::round(1000000.0 / selected)))
            : static_cast<uint32_t>(std::max(
                  1.0,
                  std::round((selected / 360.0) * (1000000.0 / std::max(0.001, cameraSettings.fps)))));
        if (std::abs(static_cast<int64_t>(cameraSettings.shutterUs) - static_cast<int64_t>(shutterUs)) < 25)
            return;
        dispatch("set_shutter_us", { { "value", std::to_string(shutterUs) } });
        return;
    }

    if (target == "focus_peaking_threshold") {
        const double value = analogMappedValue(event, 0.0, 1.0, 0.01);
        if (std::abs(uiSettings.focusPeakingThreshold - value) < 0.005)
            return;
        dispatch("set_focus_peaking_threshold", { { "value", compactNumber(value) } });
        return;
    }

    if (target == "zebra_threshold") {
        const double value = analogMappedValue(event, 0.0, 1.0, 0.01);
        if (std::abs(uiSettings.zebraThreshold - value) < 0.005)
            return;
        dispatch("set_zebra_threshold", { { "value", compactNumber(value) } });
        return;
    }

    if (target == "input_volume") {
        const int volume = static_cast<int>(std::llround(analogMappedValue(event, 0.0, 100.0, 1.0)));
        if (uiSettings.inputVolume == volume)
            return;
        dispatch("set_input_volume", { { "value", std::to_string(volume) } });
        return;
    }

    if (target == "lens_focus") {
        const hardware::cef168::Status lensStatus = lens_.read(false);
        const auto &data = lensStatus.data;
        const auto range = hardware::cef168::statusFocusRange(lensStatus);
        if (!data || !range)
            return;
        const int position = static_cast<int>(std::llround(analogMappedValue(event, range->first, range->second, 1.0)));
        if (position == data->focusCurrent)
            return;
        dispatch("set_lens", { { "focus", std::to_string(position) } });
        return;
    }

    if (target == "lens_iris") {
        const double iris = hardware::cef168::irisAtFraction(event.normalized, lens_.settings());
        if (const auto current = lens_.iris(); current && std::abs(*current - iris) < 0.005)
            return;
        dispatch("set_lens", { { "iris", compactNumber(iris) } });
        return;
    }

    if (target == "headphone_volume") {
        const int volume = static_cast<int>(std::llround(analogMappedValue(event, 0.0, 100.0, 1.0)));
        if (uiSettings.headphoneVolume == volume)
            return;
        dispatch("set_headphone_volume", { { "value", std::to_string(volume) } });
        return;
    }

    if (target == "preview_wipe" || target == "preview_opacity") {
        // Wipe and stack opacity of the single-camera views (design v2.5 A5), 0..100.
        const int percent = static_cast<int>(std::llround(analogMappedValue(event, 0.0, 100.0, 1.0)));
        const bool wipe = target == "preview_wipe";
        if ((wipe ? uiSettings.previewWipe : uiSettings.previewOpacity) == percent)
            return;
        dispatch("set_preview_source", { { wipe ? "wipe" : "opacity", std::to_string(percent) } });
        return;
    }

    if (target == "camera_controls_opacity") {
        const double opacity = analogMappedValue(event, 0.15, 1.0, 0.01);
        if (std::abs(uiSettings.cameraControlsOpacity - opacity) < 0.005)
            return;
        dispatch("set_camera_controls_opacity", { { "value", compactNumber(opacity) } });
        return;
    }

    std::cerr << "Hardware analog input ignored: unknown target '" << event.target << "'.\n";
}

bool ApertarCoreApp::handlePowerButtonPress(bool doublePress)
{
    if (!running_.load(std::memory_order_relaxed)) return true;
    if (camera_.state() == CameraState::Standby) {
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"standby_power_wake\"}");
        handleHardwareInputAction("standby_power_wake");
        return true;
    }
    lastUserActivityMs_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    if (!doublePress) {
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"power_button_press\"}");
        return false;
    }
    // Cancel the UI's shutdown hold before attempting standby, even when busy.
    publishEvent("{\"event\":\"hardware_action\",\"action\":\"standby_power_sleep\"}");
    ControlCommand command;
    command.name = "enter_standby";
    dispatchHardwareInputCommand(std::move(command));
    return true;
}

// True when the press only woke the camera from Standby: the input then counts nothing more from it.
bool ApertarCoreApp::handleHardwareInputAction(const std::string &action, bool buttonPress)
{
    if (!running_.load(std::memory_order_relaxed) || action.empty())
        return false;

    const auto actions = hardware::parseButtonActions(action, [](const std::string &token) { return token; });
    if (!actions.error.empty()) {
        std::cerr << "Hardware input mapping ignored: " << actions.error << '\n';
        return false;
    }
    // Keep one button's sequence together across GPIO, I2C and analog inputs.
    std::lock_guard<std::mutex> sequenceLock(hardwareInputSequenceMutex_);
    if (camera_.state() == CameraState::Standby) {
        if (!buttonPress)
            return false;
        ControlCommand wake;
        wake.name = "wake";
        dispatchHardwareInputCommand(std::move(wake));
        return true;
    }
    lastUserActivityMs_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    for (const auto &singleAction : actions.actions) {
        if (!running_.load(std::memory_order_relaxed)) break;
        if (!buttonPress && (singleAction == "standby" || singleAction == "standby_toggle")) continue;
        handleSingleHardwareInputAction(singleAction);
        if (camera_.state() == CameraState::Standby) break;
    }
    return false;
}

void ApertarCoreApp::handleSingleHardwareInputAction(const std::string &action)
{
    if (const int slot = hardware::scriptActionSlot(action); slot >= 0) {
        hardwareScriptRunner_.request(editableHardwareConfigPath().string(), unsigned(slot));
        return;
    }
    if (action == "zoom_toggle") {
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"zoom_toggle\"}");
        return;
    }

    auto dispatch = [this](std::string commandName,
                           std::map<std::string, std::string> fields = {}) {
        ControlCommand command;
        command.name = std::move(commandName);
        command.fields = std::move(fields);
        return dispatchHardwareInputCommand(std::move(command));
    };

    if (action == "standby" || action == "standby_toggle") {
        dispatch("enter_standby");
        return;
    }

    const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
    const CaptureSettings cameraSettings = camera_.settings();

    // Dual view (design v2.5 A5): everything goes through set_preview_source, so the HDMI and the WebUI follow.
    if (action == "preview_wipe_up" || action == "preview_wipe_down") {
        const int wipe = std::clamp(uiSettings.previewWipe + (action == "preview_wipe_up" ? 5 : -5), 0, 100);
        if (wipe != uiSettings.previewWipe)
            dispatch("set_preview_source", { { "wipe", std::to_string(wipe) } });
        return;
    }
    // Lens (Pinefeat): everything goes through set_lens. The iris step is the configured number of thirds.
    if (action == "lens_focus_up" || action == "lens_focus_down") {
        dispatch("set_lens", { { "focus_step", action == "lens_focus_up" ? "1" : "-1" } });
        return;
    }
    if (action == "lens_iris_up" || action == "lens_iris_down") {
        const int thirds = hardware::cef168::loadStepSettings().irisStepThirds;
        dispatch("set_lens", { { "iris_step", std::to_string(action == "lens_iris_up" ? thirds : -thirds) } });
        return;
    }
    if (action == "lens_calibrate") {
        dispatch("set_lens", { { "calibrate", "true" } });
        return;
    }
    if (action == "lens_autofocus") {
        dispatch("set_lens", { { "autofocus", "once" } });
        return;
    }
    if (action == "preview_opacity_up" || action == "preview_opacity_down") {
        const int opacity = std::clamp(uiSettings.previewOpacity + (action == "preview_opacity_up" ? 5 : -5), 0, 100);
        if (opacity != uiSettings.previewOpacity)
            dispatch("set_preview_source", { { "opacity", std::to_string(opacity) } });
        return;
    }
    if (action == "preview_stack") {
        dispatch("set_preview_source", { { "stack", uiSettings.previewStack ? "false" : "true" } });
        return;
    }
    if (action == "preview_wipe_direction") {
        dispatch("set_preview_source", { { "wipe_direction", uiSettings.previewWipeDirection == "Vertical" ? "horizontal" : "vertical" } });
        return;
    }
    if (action == "preview_view") {
        const auto &labels = apertar::dualsettings::kPreviewSources;
        size_t next = 0;
        for (size_t i = 0; i < labels.size(); ++i)
            if (uiSettings.previewSource == labels[i])
                next = (i + 1) % labels.size();
        dispatch("set_preview_source", { { "value", labels[next] } });
        return;
    }
    if (action == "preview_swap") {
        dispatch("set_preview_source", { { "swap", "true" } });
        return;
    }

    if (action == "ev_up" || action == "ev_down") {
        const double ev = std::clamp(cameraSettings.exposureCompensation +
            (action == "ev_up" ? 1.0 / 3.0 : -1.0 / 3.0), -3.0, 3.0);
        dispatch("set_exposure_compensation", {{"value", compactNumber(ev)}});
        return;
    }
    if (const auto ev = parseHardwareActionNumber(action, {"evm", "ev"})) {
        dispatch("set_exposure_compensation", {{"value", compactNumber(action.rfind("evm", 0) == 0 ? -*ev : *ev)}});
        return;
    }

    if (const auto fps = parseHardwareActionNumber(action, { "fps" })) {
        if (*fps > 0.0) {
            dispatch("set_fps", { { "value", compactNumber(*fps) } });
            return;
        }
    }

    if (const auto resolution = parseHardwareActionResolution(action)) {
        dispatch("set_resolution", {
            { "width", std::to_string(resolution->width) },
            { "height", std::to_string(resolution->height) },
        });
        return;
    }

    if (const auto iso = parseHardwareActionNumber(action, { "iso" })) {
        if (*iso > 0.0) {
            dispatch("set_iso", { { "value", std::to_string(static_cast<uint32_t>(std::llround(*iso))) } });
            return;
        }
    }

    if (const auto shutterUs = parseHardwareActionShutterSeconds(action)) {
        dispatch("set_shutter_us", { { "value", std::to_string(*shutterUs) } });
        return;
    }

    if (const auto shutterAngle = parseHardwareActionNumber(action, { "shutter_angle", "shutterangle" })) {
        if (*shutterAngle > 0.0) {
            const uint32_t shutterUs = static_cast<uint32_t>(std::max(
                1.0,
                std::round((*shutterAngle / 360.0) * (1000000.0 / std::max(0.001, cameraSettings.fps)))));
            dispatch("set_shutter_us", { { "value", std::to_string(shutterUs) } });
            return;
        }
    }

    if (const auto shutterDenominator = parseHardwareActionShutterSpeedDenominator(
            action, { "shutter_speed", "shutterspeed", "shutter_s" })) {
        if (*shutterDenominator > 0.0) {
            const uint32_t shutterUs = static_cast<uint32_t>(
                std::max(1.0, std::round(1000000.0 / *shutterDenominator)));
            dispatch("set_shutter_us", { { "value", std::to_string(shutterUs) } });
            return;
        }
    }

    if (const auto shutterValue = parseHardwareActionShutterSpeedDenominator(action, { "shutter" })) {
        if (*shutterValue > 0.0) {
            const auto shutterSuffix = hardwareActionSuffix(action, { "shutter" });
            const bool speedSyntax = shutterSuffix &&
                (shutterSuffix->rfind("1/", 0) == 0 || shutterSuffix->rfind("1_", 0) == 0);
            const bool useShutterSpeed = speedSyntax || uiSettings.photoModeEnabled || camera_.timelapseActive();
            const uint32_t shutterUs = useShutterSpeed
                ? static_cast<uint32_t>(std::max(1.0, std::round(1000000.0 / *shutterValue)))
                : static_cast<uint32_t>(std::max(
                      1.0,
                      std::round((*shutterValue / 360.0) * (1000000.0 / std::max(0.001, cameraSettings.fps)))));
            dispatch("set_shutter_us", { { "value", std::to_string(shutterUs) } });
            return;
        }
    }

    if (const auto kelvin = parseHardwareActionNumber(action, { "wb", "white_balance", "whitebalance" })) {
        if (*kelvin > 0.0) {
            const auto clamped = std::clamp<uint32_t>(
                static_cast<uint32_t>(std::llround(*kelvin)), 2500u, 8000u);
            dispatch("set_wb", { { "kelvin", std::to_string(clamped) } });
            return;
        }
    }

    if (const auto mode = pcfSettingStepMode(action, "fps")) {
        const std::vector<double> options = availablePcfFpsOptions(cameraSettings, camera_.sensorName(), uiSettings.fpsSteps);
        if (uiSettings.fpsFree) {
            dispatch("set_fps", { { "value", compactNumber(freeStepValue(cameraSettings.fps, uiSettings.fpsFreeIncrement, options, *mode)) } });
            return;
        }
        const size_t currentIndex = nearestPcfPresetIndex(options, cameraSettings.fps);
        const size_t nextIndex = nextPcfPresetIndex(currentIndex, options.size(), *mode);
        dispatch("set_fps", { { "value", compactNumber(options[nextIndex]) } });
        return;
    }

    if (action == "clear_hdr") {
        // IMX585, raw formats: Clear HDR on or off. On asks for 16-bit; the touch UI's resolution button stays at 12-bit.
        if (lowerAscii(camera_.sensorName()).find("imx585") == std::string::npos || cameraSettings.photoModeEnabled ||
            (cameraSettings.recordingFormat != RecordingFormat::Cdng && cameraSettings.recordingFormat != RecordingFormat::Mlv)) {
            std::cerr << "Hardware input action ignored: clear_hdr needs the IMX585 recording CinemaDNG or MLV.\n";
            return;
        }
        if (cameraSettings.clearHdr) {
            dispatch("set_clear_hdr", { { "enabled", "false" } });
        } else {
            dispatch("set_clear_hdr", { { "enabled", "true" } });
            dispatch("set_raw_bit_depth", { { "value", "16" } });
        }
        return;
    }

    // Color profile, the recorded look: ProRes sets its colour profile, CinemaDNG its preview profile (the DNG stays raw).
    // Core turns a change down during a take; each change restarts the stream.
    static constexpr std::pair<std::string_view, std::string_view> kColorProfileActions[] = {
        { "color_profile", "next" },
        { "color_profile_standard", "standard" },
        { "color_profile_arri_logc4", "arri_logc4" },
        { "color_profile_sony_slog3", "sony_slog3" },
        { "color_profile_p3_d60_linear", "p3_d60_linear" },
        { "color_profile_davinci_intermediate", "davinci_intermediate" },
    };
    for (const auto &[id, profile] : kColorProfileActions) {
        if (action != id)
            continue;
        const bool prores = cameraSettings.recordingFormat == RecordingFormat::Prores;
        const bool dng = cameraSettings.recordingFormat == RecordingFormat::Cdng ||
                         cameraSettings.recordingFormat == RecordingFormat::LossyDng;
        if (cameraSettings.photoModeEnabled || (!prores && !dng)) {
            std::cerr << "Hardware input action ignored: " << action << " applies to ProRes and CinemaDNG video.\n";
            return;
        }
        dispatch(prores ? "set_prores_color_profile" : "set_cdng_preview_color_profile", { { "value", std::string(profile) } });
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"" + escapeJson(action) + "\"}");
        return;
    }

    if (const auto mode = pcfSettingStepMode(action, "resolution")) {
        if (cameraSettings.ladderActive)    // T34: the ladder picks the resolution
            return;
        const std::vector<Resolution> options = availablePcfResolutionOptions(camera_.sensorName(), cameraSettings);
        const size_t currentIndex = nearestPcfResolutionIndex(options, cameraSettings.resolution);
        const size_t nextIndex = nextPcfPresetIndex(currentIndex, options.size(), *mode);
        dispatch("set_resolution", {
            { "width", std::to_string(options[nextIndex].width) },
            { "height", std::to_string(options[nextIndex].height) },
        });
        return;
    }

    if (const auto mode = pcfSettingStepMode(action, "iso")) {
        // Auto sits below the first value of the list (request 13), wherever auto ISO runs: not in
        // Clear HDR (lossless on the IMX585 keeps auto, under its cap).
        const std::vector<double> options = pcfIsoOptions(uiSettings.isoSteps, cameraSettings.isoMax);
        const bool autoAllowed = !cameraSettings.clearHdr;
        if (uiSettings.isoFree && !cameraSettings.isoAuto) {
            const double iso = static_cast<double>(cameraSettings.iso);
            if (autoAllowed && *mode == PcfSettingStepMode::Down && iso <= options.front() + 0.5)
                dispatch("set_iso_auto");
            else
                dispatch("set_iso", { { "value", std::to_string(static_cast<uint32_t>(std::llround(
                    freeStepValue(iso, uiSettings.isoFreeIncrement, options, *mode)))) } });
            return;
        }
        const size_t offset = autoAllowed ? 1 : 0;
        const size_t currentIndex = cameraSettings.isoAuto && autoAllowed
            ? 0
            : nearestPcfPresetIndex(options, static_cast<double>(cameraSettings.iso)) + offset;
        const size_t nextIndex = nextPcfPresetIndex(currentIndex, options.size() + offset, *mode);
        if (offset == 1 && nextIndex == 0)
            dispatch("set_iso_auto");
        else
            dispatch("set_iso", { { "value", std::to_string(static_cast<uint32_t>(options[nextIndex - offset])) } });
        return;
    }

    if (const auto mode = pcfSettingStepMode(action, "shutter")) {
        const bool useShutterSpeed = uiSettings.photoModeEnabled || camera_.timelapseActive();
        const std::vector<double> options = useShutterSpeed
            ? pcfShutterSpeedDenominatorOptions(cameraSettings.photoModeEnabled && cameraSettings.longExposureEnabled,
                                                cameraSettings.timelapseExposureLimitUs)
            : pcfShutterAngleOptions(uiSettings.shutterAngleSteps, cameraSettings.fps,
                                     uiSettings.flickerFreeShutterAngles ? uiSettings.mainsHz : 0);
        if (!useShutterSpeed && uiSettings.shutterAngleFree && !cameraSettings.shutterAuto) {
            const double angle = (static_cast<double>(cameraSettings.shutterUs) * cameraSettings.fps * 360.0) / 1000000.0;
            const double selected = freeStepValue(angle, uiSettings.shutterAngleFreeIncrement, options, *mode);
            dispatch("set_shutter_us", { { "value", std::to_string(static_cast<uint32_t>(std::max(
                1.0, std::round((selected / 360.0) * (1000000.0 / std::max(0.001, cameraSettings.fps)))))) } });
            return;
        }
        size_t currentIndex = 0;
        if (!cameraSettings.shutterAuto) {
            const double currentValue = useShutterSpeed
                ? 1000000.0 / std::max<uint32_t>(1u, cameraSettings.shutterUs)
                : (static_cast<double>(cameraSettings.shutterUs) * cameraSettings.fps * 360.0) / 1000000.0;
            currentIndex = nearestPcfPresetIndex(options, currentValue) + 1;
        }

        const size_t nextIndex = nextPcfPresetIndex(currentIndex, options.size() + 1, *mode);
        if (nextIndex == 0) {
            dispatch("set_shutter_auto");
        } else {
            const double selected = options[nextIndex - 1];
            const uint32_t shutterUs = useShutterSpeed
                ? static_cast<uint32_t>(std::max(1.0, std::round(1000000.0 / selected)))
                : static_cast<uint32_t>(std::max(
                      1.0,
                      std::round((selected / 360.0) * (1000000.0 / std::max(0.001, cameraSettings.fps)))));
            dispatch("set_shutter_us", { { "value", std::to_string(shutterUs) } });
        }
        return;
    }

    if (const auto mode = pcfSettingStepMode(action, "wb")) {
        // Auto sits below the lowest Kelvin, as for ISO, where auto WB is allowed: a tuning with a
        // calibrated WB curve, and not in Clear HDR.
        const std::vector<double> options = pcfWhiteBalanceOptions(uiSettings.wbSteps);
        const bool autoAllowed = cameraSettings.whiteBalanceAvailable && !cameraSettings.clearHdr;
        if (uiSettings.wbFree && !cameraSettings.whiteBalanceAuto) {
            const double kelvin = static_cast<double>(cameraSettings.whiteBalanceKelvin);
            if (autoAllowed && *mode == PcfSettingStepMode::Down && kelvin <= options.front() + 0.5)
                dispatch("set_wb_auto");
            else
                dispatch("set_wb", { { "kelvin", std::to_string(static_cast<uint32_t>(std::llround(
                    freeStepValue(kelvin, uiSettings.wbFreeIncrement, options, *mode)))) } });
            return;
        }
        const size_t offset = autoAllowed ? 1 : 0;
        const size_t currentIndex = cameraSettings.whiteBalanceAuto && autoAllowed
            ? 0
            : nearestPcfPresetIndex(options, static_cast<double>(cameraSettings.whiteBalanceKelvin)) + offset;
        const size_t nextIndex = nextPcfPresetIndex(currentIndex, options.size() + offset, *mode);
        if (offset == 1 && nextIndex == 0)
            dispatch("set_wb_auto");
        else
            dispatch("set_wb", { { "kelvin", std::to_string(static_cast<uint32_t>(options[nextIndex - offset])) } });
        return;
    }

    if (action == "capture") {
        if (camera_.timelapseActive()) {
            dispatch("timelapse_stop");
        } else if (uiSettings.photoModeEnabled) {
            if (photoTimelapseSecondsFromValue(uiSettings.photoTimelapse) > 0) {
                dispatch("timelapse_start", {
                    { "value", uiSettings.photoTimelapse },
                    { "format", uiSettings.photoFormat },
                });
            } else {
                dispatch("capture_photo", {
                    { "format", uiSettings.photoFormat },
                    { "count", std::to_string(photoBurstCountFromValue(uiSettings.photoBurst)) },
                });
            }
        } else if (camera_.isRecording() || soundRecordingActive() || cam1OnlyTakeActive()) {
            dispatch("record_stop");
        } else {
            dispatch("record_start");
        }
        return;
    }

    if (action == "record_toggle") {
        if (camera_.isRecording() || soundRecordingActive() || cam1OnlyTakeActive())
            dispatch("record_stop");
        else
            dispatch("record_start");
        return;
    }

    if (action == "photo") {
        dispatch("capture_photo", {
            { "format", uiSettings.photoFormat },
            { "count", std::to_string(photoBurstCountFromValue(uiSettings.photoBurst)) },
        });
        return;
    }

    if (action == "timelapse") {
        if (camera_.timelapseActive()) {
            dispatch("timelapse_stop");
        } else {
            dispatch("timelapse_start", {
                { "value", uiSettings.photoTimelapse },
                { "format", uiSettings.photoFormat },
            });
        }
        return;
    }

    if (action == "eject") {
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive() || cam1RecordingActive()) {
            std::cerr << "Hardware input eject ignored while recording or timelapse is active.\n";
            return;
        }
        dispatch("eject_media");
        return;
    }

    // Restart Apertar, reboot or shut down the Pi: as the WebUI's Restart / Power off (restart_system,
    // power_off_system); refused while a take, timelapse or sound recording runs.
    if (action == "apertar_restart" || action == "pi_reboot" || action == "pi_shutdown") {
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive() || cam1RecordingActive()) {
            std::cerr << "Hardware input " << action << " ignored while recording or timelapse is active.\n";
            return;
        }
        if (action == "pi_reboot") {
            dispatch("restart_system");
        } else if (action == "pi_shutdown") {
            dispatch("power_off_system");
        } else {
            // Core restarts itself here, so the reply goes first and systemd does the rest.
            std::thread([] {
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                std::string error;
                const std::string units = "restart apertar-ui-direct apertar-core";
                if (!runShellCommand("sudo -n systemctl --no-ask-password " + units, &error) &&
                    !runShellCommand("systemctl --no-ask-password " + units, &error))
                    std::cerr << "Restart Apertar: " << error << "\n";
            }).detach();
        }
        return;
    }

    if (action == "still_mode") {
        dispatch("set_photo_mode_enabled", {
            { "enabled", uiSettings.photoModeEnabled ? "false" : "true" },
        });
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"still_mode\"}");
        return;
    }

    // Monitoring LUT (LUT Preview): on / off, the next or previous .cube file, or one by name (lut_<name>, the name rule
    // of set_lut_preview_file). A file picked from a button also switches the LUT on.
    if (action == "lut_preview") {
        toggleSharedUiBoolAction(action, "set_lut_preview_enabled", uiSettings.lutPreviewEnabled);
        return;
    }
    if (const auto lutName = hardware::actions::suffixAfter(action, { "lut_preview", "lut" })) {
        const std::string value = action == "lut_preview_up" ? "next" : action == "lut_preview_down" ? "previous" : *lutName;
        const std::string reply = dispatch("set_lut_preview_file", { { "value", value } });
        if (reply.find("\"ok\":false") == std::string::npos && !uiSettings.lutPreviewEnabled)
            dispatch("set_lut_preview_enabled", { { "enabled", "true" } });
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"" + escapeJson(action) + "\"}");
        return;
    }

    if (action == "focus_peaking") {
        toggleSharedUiBoolAction(action, "set_focus_peaking_enabled", uiSettings.focusPeakingEnabled);
        return;
    }
    if (action == "zebra") {
        toggleSharedUiBoolAction(action, "set_zebra_enabled", uiSettings.zebraEnabled);
        return;
    }
    if (action == "false_color") {
        toggleSharedUiBoolAction(action, "set_false_color_enabled", uiSettings.falseColorEnabled);
        return;
    }
    if (action == "guides") {
        toggleSharedUiBoolAction(action, "set_guides_enabled", uiSettings.guidesEnabled);
        return;
    }
    if (action == "center_marker") {
        toggleSharedUiBoolAction(action, "set_center_marker_enabled", uiSettings.centerMarkerEnabled);
        return;
    }
    if (action == "grayscale") {
        toggleSharedUiBoolAction(action, "set_grayscale_enabled", uiSettings.grayscaleEnabled);
        return;
    }
    if (action == "smpte") {
        toggleSharedUiBoolAction(action, "set_smpte_enabled", uiSettings.smpteEnabled);
        return;
    }
    if (action == "external_monitor") {
        toggleSharedUiBoolAction(action, "set_external_monitor_enabled", uiSettings.externalMonitorEnabled);
        return;
    }
    if (action == "date_time_overlay") {
        toggleSharedUiBoolAction(action, "set_date_time_overlay_enabled", uiSettings.dateTimeOverlayEnabled);
        return;
    }
    if (action == "info_overlay") {
        // set_external_monitor_info_overlay takes enabled like the other toggles
        toggleSharedUiBoolAction(action, "set_external_monitor_info_overlay", uiSettings.externalMonitorInfoOverlay == "On");
        return;
    }
    if (action == "monitor_orientation") {
        ControlCommand command;
        command.name = "set_external_monitor_orientation";
        command.fields["value"] = uiSettings.externalMonitorOrientation == "Upside Down" ? "Landscape" : "Upside Down";
        (void)dispatchHardwareInputCommand(std::move(command));
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"" + escapeJson(action) + "\"}");
        return;
    }
    if (action == "audio_meter") {
        toggleSharedUiBoolAction(action, "set_audio_meter_enabled", uiSettings.audioMeterEnabled);
        return;
    }

    if (action == "settings" || action == "clip_browser" || action == "quick_menu") {
        publishEvent("{\"event\":\"hardware_action\",\"action\":\"" + escapeJson(action) + "\"}");
        return;
    }

    const std::string suggestion = hardware::actions::suggestion(action);
    std::cerr << "Hardware input action ignored: unknown action '" << action << "'."
              << (suggestion.empty() ? "" : " Did you mean '" + suggestion + "'?") << "\n";
}

bool ApertarCoreApp::startMediaSpeedTest(std::string *errorMessage)
{
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        if (mediaSpeedTestRunning_) {
            if (errorMessage)
                *errorMessage = "A write speed test is already running.";
            return false;
        }
    }

    joinMediaSpeedTest();

    const bool mediaMounted = isMountedPath(options_.mediaRoot);
    if (!mediaMounted) {
        if (errorMessage)
            *errorMessage = "No media is currently mounted.";
        return false;
    }

    std::error_code spaceEc;
    const std::filesystem::path existingMediaPath = nearestExistingPath(options_.mediaRoot);
    const auto mediaSpace = existingMediaPath.empty()
        ? std::filesystem::space_info{}
        : std::filesystem::space(existingMediaPath, spaceEc);
    const uint64_t freeBytes = spaceEc ? 0 : mediaSpace.available;
    const int64_t freeMiB = static_cast<int64_t>(freeBytes / (1024ull * 1024ull));
    if (freeMiB < 96) {
        if (errorMessage)
            *errorMessage = "Need at least 96 MB free to run the write speed test.";
        return false;
    }

    uint64_t testMiB = 64;
    if (freeMiB >= 1152)
        testMiB = 1024;
    else if (freeMiB >= 640)
        testMiB = 512;
    else if (freeMiB >= 320)
        testMiB = 256;
    else if (freeMiB >= 160)
        testMiB = 128;

    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        mediaSpeedTestRunning_ = true;
        mediaSpeedCurrentUsedFio_ = true;
        mediaSpeedCurrentBytes_ = testMiB * 1024ull * 1024ull;
        mediaSpeedError_.clear();
    }

    mediaSpeedThread_ = std::thread(&ApertarCoreApp::runMediaSpeedTest, this, testMiB, options_.mediaRoot);
    return true;
}

void ApertarCoreApp::runMediaSpeedTest(uint64_t testMiB, std::string mountPath)
{
    const std::string tempPath = mountPath + "/.apertar_write_speed_test.bin";
    std::error_code rmEc;
    std::filesystem::remove(tempPath, rmEc);

    bool usedFio = true;
    const auto startedAt = std::chrono::steady_clock::now();
    ShellCommandResult result = runShellCommandCapture(
        "fio --name=write_test "
        "--filename=" + shellQuote(tempPath) + " "
        "--size=" + std::to_string(testMiB) + "M "
        "--bs=1M "
        "--rw=write "
        "--direct=1 "
        "--numjobs=1 "
        "--iodepth=32");

    if (result.exitCode != 0) {
        usedFio = false;
        const uint64_t count = std::max<uint64_t>(1, testMiB / 8ull);
        result = runShellCommandCapture(
            "dd if=/dev/zero of=" + shellQuote(tempPath) + " "
            "bs=8M count=" + std::to_string(count) + " conv=fdatasync status=none");
    }

    const auto finishedAt = std::chrono::steady_clock::now();
    const double elapsedSeconds = std::max(
        0.001,
        std::chrono::duration<double>(finishedAt - startedAt).count());

    double measuredMBps = 0.0;
    std::string errorMessage;
    if (result.exitCode == 0) {
        bool parsedSpeed = false;
        if (usedFio) {
            const std::regex mbRegex(R"(WRITE:\s*bw=.*\(([-+]?\d+(?:\.\d+)?)MB/s\))");
            std::smatch mbMatch;
            if (std::regex_search(result.output, mbMatch, mbRegex)) {
                measuredMBps = std::stod(mbMatch[1].str());
                parsedSpeed = measuredMBps > 0.0;
            }
        }

        if (!parsedSpeed && usedFio) {
            const std::regex mibRegex(R"(WRITE:\s*bw=([-+]?\d+(?:\.\d+)?)MiB/s)");
            std::smatch mibMatch;
            if (std::regex_search(result.output, mibMatch, mibRegex)) {
                measuredMBps = std::stod(mibMatch[1].str()) * 1.048576;
                parsedSpeed = measuredMBps > 0.0;
            }
        }

        if (!parsedSpeed) {
            measuredMBps =
                (static_cast<double>(testMiB)) / elapsedSeconds;
        }
    } else {
        errorMessage = result.output.empty() ? "The write speed test failed." : result.output;
    }

    std::filesystem::remove(tempPath, rmEc);
    runShellCommand("sync", nullptr);

    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        mediaSpeedTestRunning_ = false;
        mediaSpeedCurrentUsedFio_ = false;
        mediaSpeedLastUsedFio_ = usedFio;
        mediaSpeedLastBytes_ = mediaSpeedCurrentBytes_;
        mediaSpeedLastWriteSpeedMBps_ = result.exitCode == 0 ? measuredMBps : 0.0;
        ladderSpeedMBps_ = mediaSpeedLastWriteSpeedMBps_;
        mediaSpeedError_ = errorMessage;
    }
    refreshLadderContext();   // a drive-limited mode may hold less on this card than the table says
}

void ApertarCoreApp::joinMediaSpeedTest()
{
    if (mediaSpeedThread_.joinable())
        mediaSpeedThread_.join();
}

namespace {
std::string mediaEventJson(const MediaSnapshot &snapshot)
{
    std::ostringstream out;
    out << "{\"event\":\"media\",\"media_state\":\"" << snapshot.stateName() << "\""
        << ",\"media_alive\":" << (snapshot.mounted() ? "true" : "false")
        << ",\"device\":\"" << escapeJson(snapshot.device) << "\""
        << ",\"fstype\":\"" << escapeJson(snapshot.fstype) << "\""
        << ",\"free_bytes\":" << snapshot.freeBytes
        << ",\"total_bytes\":" << snapshot.totalBytes
        << ",\"errno\":" << snapshot.statvfsErrno << "}";
    return out.str();
}

// {"event":"buffer",...}: small and rare, because every socket client receives every event.
// recording_dropped_frames rides along so the UIs' dropped-frames count follows the take without an event of its own.
std::string bufferEventJson(uint64_t used, uint64_t capacity, const std::string &mode, uint64_t droppedFrames)
{
    return "{\"event\":\"buffer\"," + bufferMembers(used, capacity, mode)
        + ",\"recording_dropped_frames\":" + std::to_string(droppedFrames) + "}";
}
} // namespace

// The media watcher. Two independent questions every cycle, as Cinemate asks
// them: is the media root still a mount point (/proc/mounts), and does statvfs
// on the mount root answer. A yanked drive stays in /proc/mounts until something
// unmounts it, and statvfs then fails with EIO/ENODEV; the writer would find out
// only on its next frame, and the UI never. 1 s idle, 250 ms while recording.
// This thread holds no lock anyone else waits for while it probes, so a probe
// that blocks on a hung device blocks only this thread.
void ApertarCoreApp::runMediaWatcher()
{
    MediaSnapshot previous;
    bool havePrevious = false;
    CfeHatConfig hatConfig = loadCfeHatConfig();
    std::optional<CfeHatReader> hat;
    hat.emplace(hatConfig);
    uint64_t hatGeneration = cfeHatGeneration_.load();
    std::cerr << "ApertarCore media: cfexpress hat " << (hatConfig.enabled ? "on" : "off")
              << " bus=" << hatConfig.bus << " address=0x" << std::hex << hatConfig.address << std::dec << "\n";
    // A CFexpress card pulled and pushed back is not usable until the PCIe device
    // is removed and rescanned (the automounter's remount, or a reboot), although
    // the slot reads full again. Keep that mount "removed" until its id changes.
    int pulledMountId = -1;
    bool prerollStartRequested = false;   // the start-up pre-roll is requested once per Core run
    while (mediaWatcherRunning_.load(std::memory_order_acquire)) {
        if (const uint64_t generation = cfeHatGeneration_.load(); generation != hatGeneration) {
            // T39: [cfexpress_hat] changed in a save; read the slot where the file now says.
            hatGeneration = generation;
            hatConfig = loadCfeHatConfig();
            hat.emplace(hatConfig);
            std::cerr << "ApertarCore media: cfexpress hat now " << (hatConfig.enabled ? "on" : "off") << " bus=" << hatConfig.bus
                      << " address=0x" << std::hex << hatConfig.address << std::dec << "\n";
        }
        const CardPresence slot = hat->cardPresence();
        const int mountId = mountIdForPath(options_.mediaRoot);
        if (pulledMountId >= 0 && mountId != pulledMountId)
            pulledMountId = -1;
        const bool pulled = pulledMountId >= 0;
        MediaSnapshot current = probeMediaRoot(options_.mediaRoot, pulled ? CardPresence::Absent : slot);
        if (!pulled && slot == CardPresence::Absent && current.state == MediaSnapshot::State::Removed &&
            current.card == CardPresence::Absent)
            pulledMountId = mountId;
        current.pulledSinceMount = pulledMountId >= 0;
        if (current.card != CardPresence::Unknown)
            current.card = slot;
        updateCachedMediaSnapshot(current);
        {
            std::lock_guard<std::mutex> lock(mediaStateMutex_);
            mediaSnapshot_ = current;
            mediaSnapshotValid_ = true;
        }
        if ((current.mounted() && current.totalBytes > 0 &&
             1.0 - double(current.freeBytes) / double(current.totalBytes) > 0.94) != ladderFillHigh_.load(std::memory_order_relaxed))
            refreshLadderContext();
        // The clip-name example (clip_name_example) is computed from this listing, here on the watcher's own
        // thread, so a hung medium never blocks the camera lock. Not during a take; nothing on a dead mount.
        if (!camera_.isRecording()) {
            std::set<std::string> names;
            if (current.state == MediaSnapshot::State::Mounted || current.state == MediaSnapshot::State::None) {
                std::error_code ec;
                for (std::filesystem::directory_iterator it(options_.mediaRoot, ec), end; !ec && it != end; it.increment(ec))
                    names.insert(it->path().filename().string());
            }
            camera_.setClipFolderNames(std::move(names));
        }
        // A delete made outside Core (the touch UI removes clips itself) frees space without a trim: when the
        // mounted medium gains 1 GiB or more between two polls while nothing records, ask for one. Core's own
        // deletes already request theirs; repeated requests coalesce (kb working/dng-chain, R4).
        if (havePrevious && current.mounted() && previous.mounted() && current.sameMedium(previous) &&
            current.freeBytes > previous.freeBytes && current.freeBytes - previous.freeBytes >= (1ULL << 30) &&
            !camera_.isRecording() && !mediaDeleteActive_.load())
            trimMedia("free-space");
        if (!havePrevious || !current.sameMedium(previous)) {
            std::cerr << "ApertarCore media: state=" << current.stateName()
                      << " device=" << current.device << " fstype=" << current.fstype
                      << " free_mb=" << current.freeBytes / (1024 * 1024)
                      << " errno=" << current.statvfsErrno
                      << " node=" << (current.deviceNodePresent ? 1 : 0)
                      << " nvme_state=" << (current.nvmeState.empty() ? "-" : current.nvmeState)
                      << " hat_card=" << cardPresenceName(current.card)
                      << " pulled=" << (current.pulledSinceMount ? 1 : 0) << "\n";
            publishEvent(mediaEventJson(current));
            const bool lost = havePrevious && previous.mounted() &&
                (current.state == MediaSnapshot::State::Removed || current.state == MediaSnapshot::State::None);
            if (lost) {
                playbackYield().yieldFor(playback::Hold::Media, playbackNowMs());   // T47: playback stops before anything else
                if (!blockDeviceNodeExists(previous.device))
                    clearEjectIntent(previous.device);   // a real removal, like udev "remove"
                const std::string why = current.state == MediaSnapshot::State::Removed
                    ? "Media removed during recording." : "Media was unmounted during recording.";
                if (camera_.isRecording() && camera_.flagMediaFault(why, true)) {
                    std::lock_guard<std::mutex> commandLock(commandMutex_);
                    if (camera_.checkRecordingFailure())
                        endFailedTake();
                }
            }
            // Only now the profile and the root helper: a sudo round-trip must not
            // delay the abort above (critic S11).
            // The medium decides the writer topology and the kernel knobs; classify
            // it once per change, log it, and hand the kernel side to the root helper.
            MediaProfile profile;
            if (current.mounted()) {
                profile = detectMediaProfile(current);
                std::cerr << "ApertarCore media profile: " << profile.summary() << "\n";
            }
            MediaProfile previousProfile;
            {
                std::lock_guard<std::mutex> lock(mediaStateMutex_);
                previousProfile = mediaProfile_;
                mediaProfile_ = profile;
            }
            {
                std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
                ladderSpeedMBps_ = 0.0;   // a speed test belongs to the card it ran on
            }
            refreshLadderContext();
            if (current.mounted()) {
                applyMediaTuning(profile, true);
                trimMedia("mount");   // once per mount; the worker waits for an idle medium
                clipMerge("mount");   // split clips on the new card; the merge worker waits for an idle medium too
                // The trim above is requested first; the pre-roll thread waits for it, then settles, then runs.
                storagepreroll::MountChange change;
                change.havePrevious = havePrevious;
                change.previousMounted = previous.mounted();
                change.previousDevice = previous.device;
                change.currentMounted = true;
                change.currentDevice = current.device;
                change.startDone = prerollStartRequested;
                change.formatRunning = storagePrerollFormatRunning_.load();
                const int64_t formatDone = storagePrerollFormatDoneMs_.load();
                change.msSinceFormat = formatDone > 0 ? trimNowMs() - formatDone : -1;
                if (const auto trigger = storagepreroll::triggerForMountChange(change)) {
                    if (*trigger == storagepreroll::Trigger::Start)
                        prerollStartRequested = true;
                    requestStoragePreroll(*trigger, std::nullopt);
                }
            }
            else if (previousProfile.known())
                applyMediaTuning(previousProfile, false);
        }
        previous = current;
        havePrevious = true;
        // T47: while a hold lasts, keep the yield window open 1.5 s past each cycle, so a stream that checks
        // only the window also stops for a take that began while its client stalled. Without the window's
        // own signal here, it would renew itself for ever.
        if (const std::string hold = playbackHoldReason(false); !hold.empty()) {
            playback::Hold kept = playback::Hold::Recording;
            if (hold == "writing") kept = playback::Hold::Writing;
            else if (hold == "media_test") kept = playback::Hold::MediaTest;
            else if (hold == "standby") kept = playback::Hold::Standby;
            else if (hold == "media") kept = playback::Hold::Media;
            playbackYield().yieldFor(kept, playbackNowMs(), 1500);
        }
        // T48: idle decode slots give their memory back (30 s idle, or at once in a hold); no new thread.
        playback::trimIdleFrameSlots(playbackNowMs(), !playbackHoldReason(false).empty());
        std::unique_lock<std::mutex> lock(mediaStateMutex_);
        mediaWatcherCv_.wait_for(lock, std::chrono::milliseconds(camera_.isRecording() ? 250 : 1000),
                                 [this] { return !mediaWatcherRunning_.load(std::memory_order_acquire); });
    }
}

// The "buffer" event for the touch UI and HDMI. Its own thread because the media watcher also calls things that
// wait for the controller mutex, which a stopping take holds for the whole drain, exactly when the bar must fall.
// This thread touches only camera_.frameBufferStatus() (atomics and one try_lock that never waits),
// camera_.recordingDroppedFrames() (one atomic; a change sends an event too) and publishEvent
// (no controller lock). Sent when the level changed while a take runs or the queue holds frames: once at the start,
// on every change (the loop turns every 250 ms, so at most 4 a second), and once with 0 when drained. Never in mode
// "none". 1 s sleep while idle.
void ApertarCoreApp::runBufferEvents()
{
    uint64_t sentUsed = 0;
    uint64_t sentCapacity = 0;
    std::string sentMode;
    bool open = false;
    auto sentSetting = bufferbudget::bufferSettingSnapshot();
    bool sentSafety = bufferbudget::safetyStopState().active.load(std::memory_order_acquire);
    unsigned sentStopPercent = bufferbudget::safetyStopState().stopPercent.load(std::memory_order_acquire);
    uint64_t sentFlushDiscarded = bufferbudget::safetyStopState().flushDiscarded.load(std::memory_order_acquire);
    bool sentPrerollActive = storagepreroll::prerollActive();
    bool sentPrerollAuto = storagepreroll::prerollAutomatic();
    std::string sentPrerollLast = storagepreroll::prerollLast();
    double sentPrerollFps = storagepreroll::prerollFps();
    uint64_t sentDropped = camera_.recordingDroppedFrames();
    std::string sentMerge = clipMergeStateJson();
    auto sentMergeAt = std::chrono::steady_clock::now();
    while (bufferEventsRunning_.load(std::memory_order_acquire)) {
        // {"event":"clip_merge",...}: the merge progress for the touch UI, at most once a second, and only when it
        // changed (silent during a take: the merge is paused and nothing moves).
        {
            std::string merge = clipMergeStateJson();
            const auto now = std::chrono::steady_clock::now();
            if (merge != sentMerge && now - sentMergeAt >= std::chrono::milliseconds(900)) {
                publishEvent("{\"event\":\"clip_merge\"" + merge
                             + ",\"clip_merge_enabled\":" + (bufferbudget::clipMergeRequest().load(std::memory_order_acquire) ? "true" : "false") + "}");
                sentMerge = std::move(merge);
                sentMergeAt = now;
            }
        }
        const auto buffer = camera_.frameBufferStatus();
        // The request, the plan note, the safety stop flag or its threshold changed (a button, a save, a take's plan,
        // the safety stop, the drain): one event, also when idle.
        const auto setting = bufferbudget::bufferSettingSnapshot();
        const bool safety = bufferbudget::safetyStopState().active.load(std::memory_order_acquire);
        const unsigned stopPercent = bufferbudget::safetyStopState().stopPercent.load(std::memory_order_acquire);
        const uint64_t flushDiscarded = bufferbudget::safetyStopState().flushDiscarded.load(std::memory_order_acquire);
        const bool prerollActive = storagepreroll::prerollActive();
        const bool prerollAuto = storagepreroll::prerollAutomatic();
        std::string prerollLast = storagepreroll::prerollLast();
        const double prerollFps = storagepreroll::prerollFps();
        const uint64_t dropped = camera_.recordingDroppedFrames();
        if (dropped != sentDropped
            || !(setting == sentSetting) || safety != sentSafety || stopPercent != sentStopPercent || flushDiscarded != sentFlushDiscarded ||
            prerollActive != sentPrerollActive || prerollAuto != sentPrerollAuto || prerollLast != sentPrerollLast || prerollFps != sentPrerollFps) {
            sentSetting = setting;
            sentSafety = safety;
            sentStopPercent = stopPercent;
            sentFlushDiscarded = flushDiscarded;
            sentPrerollActive = prerollActive;
            sentPrerollAuto = prerollAuto;
            sentPrerollFps = prerollFps;
            sentPrerollLast = std::move(prerollLast);
            sentDropped = dropped;
            publishEvent(bufferEventJson(buffer.used, buffer.capacity, buffer.mode, camera_.recordingDroppedFrames()));
        }
        const bool busy = buffer.mode != "none" && (buffer.recording || buffer.used > 0);
        if (busy) {
            if (!open || buffer.used != sentUsed || buffer.capacity != sentCapacity) {
                publishEvent(bufferEventJson(buffer.used, buffer.capacity, buffer.mode, camera_.recordingDroppedFrames()));
                sentUsed = buffer.used;
                sentCapacity = buffer.capacity;
                sentMode = buffer.mode;
            }
            open = true;
        } else if (open) {
            publishEvent(bufferEventJson(0, sentCapacity, sentMode, camera_.recordingDroppedFrames()));   // drained (or the format left the queue)
            open = false;
        }
        std::unique_lock<std::mutex> lock(bufferEventMutex_);
        bufferEventCv_.wait_for(lock, std::chrono::milliseconds(busy || open || sentPrerollActive ? 250 : 1000),
                                [this] { return !bufferEventsRunning_.load(std::memory_order_acquire); });
    }
}

void ApertarCoreApp::stopMediaWatcher()
{
    stopStoragePreroll();
    stopClipMerge();
    stopSdBackup();
    stopMediaTrim();
    mediaWatcherRunning_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mediaStateMutex_);
    }
    mediaWatcherCv_.notify_all();
    if (mediaWatcherThread_.joinable())
        mediaWatcherThread_.join();
    bufferEventsRunning_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(bufferEventMutex_);
    }
    bufferEventCv_.notify_all();
    if (bufferEventThread_.joinable())
        bufferEventThread_.join();
    bufferSafetyStopRunning_.store(false, std::memory_order_release);
    bufferSafetyStopCv_.notify_all();
    if (bufferSafetyStopThread_.joinable())
        bufferSafetyStopThread_.join();
}

// The buffer safety stop (CineMate's "RAM pool exhausted" stop): the write queue flags it, under its own mutex, with
// the lock-free hook set in the constructor; this thread then does the same as the record_stop button (GPIO, WebUI,
// touch UI): dispatchHardwareInputCommand -> handleCommand("record_stop") takes commandMutex_, stops audio and camera,
// syncs the tracking and publishes the events. It is a clean stop: no failRecording, no fault. Not lock-free by design.
// The same thread serves Stop on Dropped Frame: the first drop of a take (CameraController drop hook) ends the take the same way.
void ApertarCoreApp::runBufferSafetyStop()
{
    while (bufferSafetyStopRunning_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lock(bufferSafetyStopMutex_);
            // The hook sets the flag without this mutex, so a wake-up can slip between the check and the wait: 100 ms backstop.
            bufferSafetyStopCv_.wait_for(lock, std::chrono::milliseconds(100), [this] {
                return !bufferSafetyStopRunning_.load(std::memory_order_acquire) ||
                    bufferSafetyStopPending_.load(std::memory_order_acquire) ||
                    droppedFrameStopPending_.load(std::memory_order_acquire);
            });
        }
        if (!bufferSafetyStopRunning_.load(std::memory_order_acquire))
            return;
        if (droppedFrameStopPending_.exchange(false, std::memory_order_acq_rel) && camera_.isRecording()) {
            std::cerr << "ApertarCore recording: Recording stopped: a frame was dropped.\n";
            ControlCommand command;
            command.name = "record_stop";
            dispatchHardwareInputCommand(std::move(command));
            continue;
        }
        if (!bufferSafetyStopPending_.exchange(false, std::memory_order_acq_rel))
            continue;
        if (!camera_.isRecording())
            continue;   // already stopping (or stopped): ignore
        const uint64_t used = bufferSafetyStopUsed_.load(std::memory_order_relaxed);
        const uint64_t capacity = bufferSafetyStopCapacity_.load(std::memory_order_relaxed);
        const bool ram = bufferSafetyStopRam_.load(std::memory_order_relaxed);
        const uint64_t percent = capacity > 0 ? used * 100 / capacity : 0;
        std::cerr << "ApertarCore buffer: safety stop at " << percent << " % ("
                  << (ram ? used / bufferbudget::kMiB : used) << "/" << (ram ? capacity / bufferbudget::kMiB : capacity)
                  << (ram ? " MiB" : " frames") << ")\n";
        ControlCommand command;
        command.name = "record_stop";
        dispatchHardwareInputCommand(std::move(command));
    }
}

// ---- Storage pre-roll ---------------------------------------------------------------------------------------------
// CineMate's storage warm-up: a short raw take at the mode's maximum fps through the real write path, deleted at
// once (see CameraController::startStoragePreroll for what it keeps out of). Triggers: the storage_preroll command
// (always), and with [media] preroll=on (default off; APERTAR_STORAGE_PREROLL=0|1 beats the file) Core start, a card
// inserted and a format. The automatic ones wait 3 s, and for the mount's trim, so the order is trim, then pre-roll.
// One thread, a cv, coalesced requests; never on the HTTP or watcher thread.

// The guard of storagepreroll::decideGuard, filled from the live state. Takes no lock the command path holds.
storagepreroll::GuardDecision ApertarCoreApp::storagePrerollGuard(storagepreroll::Trigger trigger) const
{
    if (cam1Client_.unknown())   // design 3.4: skip until cam1 answers, or 2 s of failed connects
        return storagepreroll::GuardDecision{false, "CAM1 not known yet"};
    storagepreroll::GuardInputs in;
    const CaptureSettings settings = camera_.settings();
    const CameraState state = camera_.state();
    in.prerollActive = storagepreroll::prerollActive();
    in.recording = camera_.isRecording();
    in.soundRecording = soundRecordingActive();
    in.timelapse = camera_.timelapseActive();
    in.standby = state == CameraState::Standby;
    in.cameraReady = state == CameraState::Ready;
    in.deleteActive = mediaDeleteActive_.load();
    in.formatActive = storagePrerollFormatRunning_.load();
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        in.speedTest = mediaSpeedTestRunning_;
    }
    in.noMedia = !mediaGateBypassed() && !mediaSnapshot().mounted();
    in.mediaUsable = mediaGateError().empty();
    in.stillMode = settings.photoModeEnabled;
    in.rawFormat = settings.recordingFormat == RecordingFormat::Cdng || settings.recordingFormat == RecordingFormat::LossyDng ||
        settings.recordingFormat == RecordingFormat::Mlv;
    return storagepreroll::decideGuard(in, trigger);
}

// Only requests; repeated requests coalesce (a manual one is not replaced by an automatic one). The file and the
// environment are read here, at the moment of the request.
void ApertarCoreApp::requestStoragePreroll(storagepreroll::Trigger trigger, std::optional<unsigned> seconds)
{
    if (!storagePrerollRunning_.load())
        return;
    const storagepreroll::PrerollConf conf = storagepreroll::parsePrerollConf(hardware::configStore().currentText());
    const bool manual = trigger == storagepreroll::Trigger::Manual;
    if (!manual && !storagepreroll::automaticEnabled(std::getenv("APERTAR_STORAGE_PREROLL"), conf)) {
        std::cerr << "ApertarCore storage preroll: reason=" << storagepreroll::triggerName(trigger)
                  << " not requested (preroll is off in [media] or APERTAR_STORAGE_PREROLL=0)\n";
        return;
    }
    {
        std::lock_guard<std::mutex> lock(storagePrerollMutex_);
        if (storagePrerollPending_ && storagePrerollManual_ && !manual)
            return;
        storagePrerollPending_ = true;
        storagePrerollManual_ = manual;
        storagePrerollTrigger_ = trigger;
        storagePrerollSeconds_ = storagepreroll::effectiveSeconds(seconds, conf);
        storagePrerollDelayMs_ = manual ? 0 : 3000;
    }
    storagePrerollCv_.notify_all();
}

void ApertarCoreApp::stopStoragePreroll()
{
    storagePrerollRunning_.store(false, std::memory_order_release);
    storagePrerollStop_.store(true);
    {
        std::lock_guard<std::mutex> lock(storagePrerollMutex_);
    }
    storagePrerollCv_.notify_all();
    if (storagePrerollThread_.joinable() && storagePrerollThread_.get_id() != std::this_thread::get_id())
        storagePrerollThread_.join();
}

void ApertarCoreApp::runStoragePreroll()
{
    std::unique_lock<std::mutex> lock(storagePrerollMutex_);
    while (storagePrerollRunning_.load()) {
        storagePrerollCv_.wait(lock, [this] { return storagePrerollPending_ || !storagePrerollRunning_.load(); });
        if (!storagePrerollRunning_.load())
            break;
        const storagepreroll::Trigger trigger = storagePrerollTrigger_;
        const unsigned seconds = storagePrerollSeconds_;
        const int delayMs = storagePrerollDelayMs_;
        storagePrerollPending_ = false;
        storagePrerollStop_.store(false);
        if (delayMs > 0 && storagePrerollCv_.wait_for(lock, std::chrono::milliseconds(delayMs),
                                                      [this] { return !storagePrerollRunning_.load(); }))
            break;
        storagePrerollPending_ = false;   // requests that came during the settle delay are the same request
        lock.unlock();
        runStoragePrerollOnce(trigger, seconds);
        lock.lock();
        if (!storagePrerollManual_)
            storagePrerollPending_ = false;
    }
}

void ApertarCoreApp::runStoragePrerollOnce(storagepreroll::Trigger trigger, unsigned seconds)
{
    const bool manual = trigger == storagepreroll::Trigger::Manual;
    const int64_t startedMs = trimNowMs();
    const auto sleepMs = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    const auto logLine = [&](const char *result, double fps, uint64_t frames, uint64_t bytes, const std::string &note, uint64_t dropped = 0,
                             double measured = 0) {
        std::cerr << "ApertarCore storage preroll: reason=" << storagepreroll::triggerName(trigger) << " fps=" << fps
                  << " measured_fps=" << measured
                  << " seconds=" << seconds << " frames=" << frames << " bytes=" << bytes << " result=" << result
                  << " ms=" << (trimNowMs() - startedMs);
        if (dropped > 0)
            std::cerr << " dropped=" << dropped;
        if (!note.empty())
            std::cerr << " note=\"" << note << "\"";
        std::cerr << "\n";
    };
    const auto skip = [&](const std::string &why) {
        if (manual)
            storagepreroll::setPrerollLast("skipped: " + why);
        logLine("skipped", 0, 0, 0, why);
    };

    if (!manual) {
        // Trim first: the mount's trim is requested before this, so wait until the worker has served it (at most 2 min).
        for (int waited = 0; storagePrerollRunning_.load() && waited < 120000; waited += 200) {
            bool trimBusy;
            {
                std::lock_guard<std::mutex> lock(mediaTrimMutex_);
                trimBusy = mediaTrimPending_ || mediaTrimWorking_;
            }
            if (!trimBusy)
                break;
            sleepMs(200);
        }
        // At Core start the camera may still be coming up: wait for it (at most 30 s).
        for (int waited = 0; storagePrerollRunning_.load() && waited < 30000 && camera_.state() != CameraState::Ready &&
                             camera_.state() != CameraState::Standby; waited += 200)
            sleepMs(200);
    }
    if (!storagePrerollRunning_.load() || storagePrerollStop_.load())
        return;

    double fps = 0;
    {
        // The same lock a take starts under; the guards and the start are one step, so no take slips in between.
        std::lock_guard<std::mutex> commandLock(commandMutex_);
        if (!storagePrerollRunning_.load())
            return;
        if (camera_.checkRecordingFailure())
            endFailedTake();
        const storagepreroll::GuardDecision decision = storagePrerollGuard(trigger);
        if (!decision.run) {
            skip(decision.reason);
            return;
        }
        playbackYield().yieldFor(playback::Hold::Recording, playbackNowMs());   // a decode in flight stops first
        waitForMediaTrim("storage_preroll", 5000);
        storagepreroll::prerollState().active.store(true, std::memory_order_release);
        std::string error;
        if (!camera_.startStoragePreroll(&error, &fps)) {
            storagepreroll::setPrerollLast("failed: " + error);
            storagepreroll::prerollState().active.store(false, std::memory_order_release);
            logLine("failed", 0, 0, 0, error);
            return;
        }
        storagepreroll::prerollState().fps.store(fps, std::memory_order_release);
    }

    // The take runs on its own; this thread only watches the clock and the medium. No commandMutex_ here.
    const auto began = std::chrono::steady_clock::now();
    std::string abort;
    while (true) {
        if (!storagePrerollRunning_.load() || storagePrerollStop_.load())
            break;
        if (std::chrono::steady_clock::now() - began >= std::chrono::seconds(seconds))
            break;
        if (const std::string error = camera_.storagePrerollError(); !error.empty()) {
            abort = error;
            break;
        }
        if (!mediaGateBypassed() && !mediaSnapshot().mounted()) {
            abort = "Media was removed during the pre-roll.";
            break;
        }
        sleepMs(25);
    }
    const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    // Every queued frame is written and synced, the clip folder is deleted, the settings come back.
    const CameraController::StoragePrerollResult result = camera_.finishStoragePreroll();
    const std::string error = !result.error.empty() ? result.error : abort;
    if (error.empty()) {
        std::string text = storagepreroll::lastOk(took, result.fps, result.frames, result.bytes, result.measuredFps);
        if (result.dropped > 0)
            text += " (" + std::to_string(result.dropped) + " dropped)";
        storagepreroll::setPrerollLast(text);
        logLine("ok", result.fps, result.frames, result.bytes, "", result.dropped, result.measuredFps);
    } else {
        storagepreroll::setPrerollLast("failed: " + error);
        logLine("failed", result.fps, result.frames, result.bytes, error, result.dropped, result.measuredFps);
    }
    storagepreroll::prerollState().fps.store(0.0, std::memory_order_release);
    storagepreroll::prerollState().active.store(false, std::memory_order_release);
    // The deleted clip (0.7 GB at 4K lossless, 1.4 GB at 4K 12-bit 60 fps) would otherwise sit untrimmed under the
    // next take; the trim is quick (927 GB in 0.47 s measured) and runs only while the medium is idle.
    trimMedia("delete");
}

MediaSnapshot ApertarCoreApp::mediaSnapshot() const
{
    {
        std::lock_guard<std::mutex> lock(mediaStateMutex_);
        if (mediaSnapshotValid_)
            return mediaSnapshot_;
    }
    // Before the watcher's first cycle answer from a direct probe (start-up only).
    return cachedMediaSnapshotOrProbe(options_.mediaRoot);
}

// The record gate: mounted, alive and not full. One gate in handleCommand covers
// the socket, the WebUI and the hardware buttons. APERTAR_MEDIA_REQUIRE_MOUNT=0
// disables it for a development machine whose media root is a plain directory.
// True when the record gate is off (a development machine with a plain directory as media root).
bool ApertarCoreApp::mediaGateBypassed() const
{
    if (options_.simulateCamera)
        return true;
    const char *env = std::getenv("APERTAR_MEDIA_REQUIRE_MOUNT");
    return env && env[0] == '0';
}

// T47: may playback read the card now? One rule for every playback route (design §2.7). The yield
// window is what a command that starts a take opens before it touches the camera.
std::string ApertarCoreApp::playbackHoldReason(bool withYield) const
{
    playback::HoldSignals s;
    s.recording = camera_.isRecording();
    s.soundRecording = soundRecordingActive();
    s.timelapse = camera_.timelapseActive();
    s.writesPending = camera_.mediaWritesPending();
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        s.speedTest = mediaSpeedTestRunning_;
    }
    s.standby = camera_.state() == CameraState::Standby;
    s.mediaUsable = mediaSnapshot().mounted() || mediaGateBypassed();
    if (withYield)
        s.yieldReason = playbackYield().reasonIfActive(playbackNowMs());
    return playback::holdName(playback::playbackHoldFor(s));
}

std::string ApertarCoreApp::mediaGateError() const
{
    if (mediaGateBypassed())
        return {};
    const MediaSnapshot snapshot = mediaSnapshot();
    switch (snapshot.state) {
    case MediaSnapshot::State::Mounted:
        break;
    case MediaSnapshot::State::Removed:
        if (snapshot.pulledSinceMount && snapshot.card == CardPresence::Present)
            return "The card was pulled while mounted. Eject and mount it again (or reboot) before recording.";
        return "Media was removed. Insert or mount media before recording.";
    case MediaSnapshot::State::Error:
        return "Media is not answering (errno " + std::to_string(snapshot.statvfsErrno) + "). Check the drive.";
    case MediaSnapshot::State::None:
        return "No media mounted at " + options_.mediaRoot + ".";
    }
    // One second of 16-bit 4K at 25 fps is ~415 MB; the floor is a last line, not
    // a time-left estimate (critic Y11). Per-format floors are the next step.
    uint64_t minFreeMiB = 1024;
    if (const char *env = std::getenv("APERTAR_MEDIA_MIN_FREE_MB"); env && *env)
        minFreeMiB = static_cast<uint64_t>(std::max(0L, std::strtol(env, nullptr, 10)));
    if (snapshot.totalBytes > 0 && snapshot.freeBytes < minFreeMiB * 1024 * 1024)
        return "Media is full (" + std::to_string(snapshot.freeBytes / (1024 * 1024)) + " MB free).";
    return {};
}

MediaProfile ApertarCoreApp::mediaProfile() const
{
    std::lock_guard<std::mutex> lock(mediaStateMutex_);
    return mediaProfile_;
}

// The camera reads TDN, phase lock and Log itself; the rest of what the known limits depend on lives here: the
// storage, the filesystem, how full the card is, the aids, the audio and the clip split. Pushed at a media change,
// when the card crosses 94 percent, after a switch or a preset and after set_frames_per_folder.
void ApertarCoreApp::refreshLadderContext()
{
    const MediaProfile profile = mediaProfile();
    uint64_t total = 0, free = 0;
    {
        std::lock_guard<std::mutex> lock(mediaStateMutex_);
        total = mediaSnapshot_.totalBytes;
        free = mediaSnapshot_.freeBytes;
    }
    const SharedUiSettingsSnapshot ui = readSharedUiSettings();
    sustained::Context context;
    switch (profile.mediaClass) {
    case MediaClass::PiNvme:
        context.storage = sustained::Kind::Nvme;
        break;
    case MediaClass::UsbUas:
        context.storage = sustained::Kind::UsbSsd;
        break;
    default:   // no column for this storage: the USB SSD's stands in
        context.storage = sustained::Kind::UsbSsd;
        context.storageMeasured = false;
        break;
    }
    context.fatLike = profile.filesystem == MediaFilesystem::Exfat || profile.filesystem == MediaFilesystem::Vfat;
    context.fillFraction = total > 0 ? 1.0 - double(free) / double(total) : 0.0;
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        context.speedMBps = ladderSpeedMBps_;
    }
    context.aidsOn = ui.focusPeakingEnabled || ui.zebraEnabled;
    context.audioOn = ui.recordAudioEnabled;
    const bufferbudget::SplitMode split = bufferbudget::splitModeRequest().load(std::memory_order_acquire);
    context.splitOn = split != bufferbudget::SplitMode::Off;
    context.splitAuto = split == bufferbudget::SplitMode::Auto;
    ladderFillHigh_.store(context.fillFraction > 0.94, std::memory_order_relaxed);
    camera_.setLadderContext(context);
}

// Kernel-side knobs (block queue, vm.dirty_*) need root; Core hands them to
// /usr/local/libexec/apertar-media-tune through sudo -n, for the recording
// target only, and asks it to restore when that medium goes away. Without the
// helper the camera runs exactly as before, with one journal line saying so.
void ApertarCoreApp::applyMediaTuning(const MediaProfile &profile, bool apply)
{
    // Opt-in (APERTAR_MEDIA_TUNE=1). 16-bit 4K25 ran clean without it (2026-10-27
    // C0002), and its dirty-page limits would undo the once-a-second sync's bound
    // on what a pulled card loses.
    // Without the environment variable the media tuning file's kernel_tune decides.
    if (const char *env = std::getenv("APERTAR_MEDIA_TUNE"); env) {
        if (env[0] != '1')
            return;
    } else if (!loadMediaTuneLogged(mediaClassName(profile.mediaClass), mediaFilesystemName(profile.filesystem))
                    .kernelTune.value_or(false)) {
        return;
    }
    if (profile.rootDisk.empty())
        return;
    static const char *const helper = "/usr/local/libexec/apertar-media-tune";
    std::error_code ec;
    if (!std::filesystem::exists(helper, ec)) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            std::cerr << "ApertarCore media: " << helper
                      << " not installed; block-queue and dirty-page tuning skipped\n";
        }
        return;
    }
    std::string commandError;
    const std::string command = std::string("sudo -n ") + helper + (apply ? " apply " : " restore ") +
        shellQuote(profile.rootDisk) + " " + mediaClassName(profile.mediaClass) + " " +
        mediaFilesystemName(profile.filesystem);
    if (!runShellCommand(command, &commandError))
        std::cerr << "ApertarCore media: tuning helper failed: " << commandError << "\n";
    else
        std::cerr << "ApertarCore media: tuning " << (apply ? "applied" : "restored") << " for "
                  << profile.rootDisk << " (" << mediaClassName(profile.mediaClass) << ")\n";
}

// ---- Media trim -------------------------------------------------------------------------------------------------
// The exFAT NVMe stalls after about 0.9 TB of writing since the last discard (hardware log). Core asks the root
// helper /usr/local/libexec/apertar-media-trim (sudo -n, like apertar-media-tune) to trim the recording drive after
// a delete batch that freed at least 1 GiB and when the drive is mounted. The trim takes a lock the writers also
// need, so it only runs while nothing uses the medium and never overlaps a take (see waitForMediaTrim).
// APERTAR_MEDIA_TRIM=0 switches the whole feature off.

// Only requests a trim; the worker thread does it. Repeated requests coalesce into one.
void ApertarCoreApp::trimMedia(const std::string &reason)
{
    if ((mediaTrimEnvOff() || !mediaTrimSetting_.load()) || !mediaTrimWorkerRunning_.load())
        return;
    {
        std::lock_guard<std::mutex> lock(mediaTrimMutex_);
        if (reason == "mount") {
            // A new mount is a new device state: forget "unsupported" and the failure back-off.
            mediaTrimUnsupported_ = false;
            mediaTrimFailures_ = 0;
            mediaTrimBackoffRounds_ = 0;
            mediaTrimBackoffUntilMs_ = 0;
        }
        mediaTrimPending_ = true;
        mediaTrimReason_ = reason;
    }
    mediaTrimCv_.notify_all();
}

// Called in the delete handlers with the free space measured before the batch.
void ApertarCoreApp::trimMediaAfterDelete(uint64_t freeBefore)
{
    if ((mediaTrimEnvOff() || !mediaTrimSetting_.load()))
        return;
    const uint64_t freeAfter = mediaFreeBytesNow(options_.mediaRoot);
    if (freeAfter > freeBefore && freeAfter - freeBefore >= (1ULL << 30))
        trimMedia("delete");
}

// True when nothing uses the medium. Takes no lock the command path holds.
bool ApertarCoreApp::mediaTrimMayRun() const
{
    if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive() || camera_.mediaWritesPending() ||
        mediaDeleteActive_.load() || storagepreroll::prerollActive() || camera_.state() == CameraState::Standby ||
        sdBackupRunning_.load())
        return false;
    if (cam1HoldsMedium())   // cam1 unknown, recording or writing: both Cores write one card
        return false;
    if (trimNowMs() < mediaTrimBlockUntilMs_.load())
        return false;
    std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
    return !mediaSpeedTestRunning_;
}

void ApertarCoreApp::runMediaTrim()
{
    static const char *const helper = "/usr/local/libexec/apertar-media-trim";
    static bool warned = false;
    std::unique_lock<std::mutex> lock(mediaTrimMutex_);
    while (mediaTrimWorkerRunning_.load()) {
        mediaTrimWorking_ = false;
        mediaTrimCv_.wait(lock, [this] { return mediaTrimPending_ || !mediaTrimWorkerRunning_.load(); });
        if (!mediaTrimWorkerRunning_.load())
            break;
        const std::string reason = mediaTrimReason_;
        mediaTrimPending_ = false;
        mediaTrimWorking_ = true;   // from here to the next wait: a request is being served (the storage pre-roll waits for it)
        const std::string path = options_.mediaRoot;
        auto finish = [&](const char *result, uint64_t bytes, uint64_t ms) {
            mediaTrimLastResult_ = result;
            mediaTrimLastBytes_ = bytes;
            mediaTrimLastMs_ = ms;
            mediaTrimLastUnix_ = static_cast<int64_t>(std::time(nullptr));
            std::cerr << "ApertarCore media: trim " << path << " reason=" << reason << " result=" << result
                      << " bytes=" << bytes << " ms=" << ms << "\n";
        };

        std::error_code ec;
        if (!std::filesystem::exists(helper, ec)) {
            if (!warned) {
                warned = true;
                std::cerr << "ApertarCore media: " << helper << " not installed; trim of the recording drive skipped.\n"
                          << "  Install: sudo install -m 0755 -o root -g root ~/ApertarCore/scripts/apertar-media-trim "
                          << helper << "\n"
                          << "  and the sudoers rule: config/apertar-media-trim.sudoers in /etc/sudoers.d/\n";
            }
            continue;
        }
        if (mediaTrimUnsupported_ && mediaTrimUnsupportedMountId_ == mountIdForPath(path))
            continue;   // logged once when exit 3 came
        if (trimNowMs() < mediaTrimBackoffUntilMs_) {
            finish("skipped", 0, 0);
            continue;
        }

        // Wait for an idle medium. A take may run for a long time; the request stays pending and runs after it.
        bool idle = false;
        while (mediaTrimWorkerRunning_.load()) {
            lock.unlock();
            const bool ok = mediaTrimMayRun();
            lock.lock();
            // Checked under the mutex: waitForMediaTrim sets the block first, then takes this mutex, so either it
            // sees busy (and waits) or this sees the block.
            if (ok && trimNowMs() >= mediaTrimBlockUntilMs_.load()) {
                idle = true;
                break;
            }
            mediaTrimCv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return !mediaTrimWorkerRunning_.load(); });
        }
        if (!mediaTrimWorkerRunning_.load())
            break;
        if (!idle) {
            finish("skipped", 0, 0);
            continue;
        }
        if (!isMountedPath(path)) {
            finish("skipped", 0, 0);
            continue;
        }

        mediaTrimBusy_ = true;
        mediaTrimKilled_.store(false);
        const int mountId = mountIdForPath(path);
        const int64_t startedMs = trimNowMs();
        lock.unlock();
        std::string output;
        const int code = runTrimHelperProcess(helper, path, mediaTrimPid_, output);
        lock.lock();
        const uint64_t ms = static_cast<uint64_t>(trimNowMs() - startedMs);
        mediaTrimBusy_ = false;

        uint64_t bytes = 0;
        if (code == 0) {
            const size_t open = output.find('(');
            if (open != std::string::npos)
                bytes = std::strtoull(output.c_str() + open + 1, nullptr, 10);
        }
        const bool killed = mediaTrimKilled_.load();
        if (code == 0) {
            mediaTrimFailures_ = 0;
            mediaTrimBackoffRounds_ = 0;
            finish("trimmed", bytes, ms);
            clipMerge("trim");
        } else if (code == 3) {
            mediaTrimUnsupported_ = true;
            mediaTrimUnsupportedMountId_ = mountId;
            finish("unsupported", 0, ms);
        } else if (killed || code == 4) {
            finish("timeout", 0, ms);
            if (!killed && ++mediaTrimFailures_ >= 3) {
                mediaTrimFailures_ = 0;
                mediaTrimBackoffUntilMs_ = trimNowMs() + (mediaTrimBackoffRounds_++ == 0 ? 60000 : 600000);
            }
        } else {
            finish("failed", 0, ms);
            if (!output.empty())
                std::cerr << "ApertarCore media: trim helper said: " << output << "\n";
            if (++mediaTrimFailures_ >= 3) {
                mediaTrimFailures_ = 0;
                mediaTrimBackoffUntilMs_ = trimNowMs() + (mediaTrimBackoffRounds_++ == 0 ? 60000 : 600000);
            }
        }
        mediaTrimCv_.notify_all();
    }
}

// The trim fields of the state JSON, with a leading comma.
std::string ApertarCoreApp::mediaTrimStateJson() const
{
    std::lock_guard<std::mutex> lock(mediaTrimMutex_);
    return ",\"media_trim_last_result\":\"" + escapeJson(mediaTrimLastResult_) + "\"" +
        ",\"media_trim_last_bytes\":" + std::to_string(mediaTrimLastBytes_) +
        ",\"media_trim_last_ms\":" + std::to_string(mediaTrimLastMs_) +
        ",\"media_trim_last_unix\":" + std::to_string(mediaTrimLastUnix_) +
        ",\"media_trim_running\":" + (mediaTrimBusy_ ? "true" : "false");
}

void ApertarCoreApp::stopMediaTrim()
{
    mediaTrimWorkerRunning_.store(false);
    if (const pid_t pid = mediaTrimPid_.load(); pid > 0) {
        mediaTrimKilled_.store(true);
        ::kill(pid, SIGTERM);
    }
    {
        std::lock_guard<std::mutex> lock(mediaTrimMutex_);
    }
    mediaTrimCv_.notify_all();
    if (mediaTrimThread_.joinable())
        mediaTrimThread_.join();
}

// ---- SD card backup ---------------------------------------------------------------------------------------------
// The root helper /usr/local/libexec/apertar-sd-backup (sudo -n, like apertar-media-trim) copies the SD card to an
// image on the recording drive, shrinks it with PiShrink and compresses it with xz. It reports on stdout:
//   phase copy <total> | progress <n> | phase shrink | phase compress <total> | progress <n> | done <path> <size>
// One worker thread runs it; cancel_sd_backup sends SIGTERM to the sudo process, which relays it to the helper.
// While it runs (sdBackupRunning_), takes, still captures, media actions, trim and clip merge wait.

namespace {
std::string formatGiB(uint64_t bytes)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f GB", static_cast<double>(bytes) / 1073741824.0);
    return text;
}

int64_t sdBackupUnixMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// The text a person reads when the helper ended with `code`; `tail` holds its last stderr lines.
std::string sdBackupErrorText(int code, const std::string &tail)
{
    if (code == 5 && tail.find("PiShrink") != std::string::npos)
        return "PiShrink is needed: install it as in README \xE2\x80\xBA System tools.";
    if (code == 5)
        return "A tool for the SD backup is missing (" + tail + "). Install it as in README \xE2\x80\xBA System tools.";
    if (code == 6) {
        unsigned long long need = 0, freeBytes = 0;
        const size_t at = tail.find("needs ");
        if (at != std::string::npos &&
            std::sscanf(tail.c_str() + at, "needs %llu bytes free (%*[^;]; %llu bytes", &need, &freeBytes) == 2)
            return "The recording drive needs " + formatGiB(need) + " free; " + formatGiB(freeBytes) + " is free.";
        return "The recording drive needs more free space for the SD backup.";
    }
    if (tail.find("password is required") != std::string::npos || tail.find("not allowed") != std::string::npos ||
        tail.find("may not run sudo") != std::string::npos || tail.find("command not found") != std::string::npos ||
        tail.find("sudoers") != std::string::npos)
        return "Install the SD backup helper as in README \xE2\x80\xBA Back up the SD card.";
    std::string text = "The SD backup stopped (exit " + std::to_string(code) + ")";
    if (!tail.empty())
        text += ": " + tail;
    return text;
}
} // namespace

bool ApertarCoreApp::startSdBackup(bool compress, std::string *error)
{
    static const char *const helper = "/usr/local/libexec/apertar-sd-backup";
    auto fail = [&](const std::string &message) {
        if (error)
            *error = message;
        return false;
    };
    if (sdBackupRunning_.load())
        return fail("An SD backup is running.");
    if (camera_.isRecording() || soundRecordingActive() || cam1RecordingActive() || camera_.timelapseActive() ||
        camera_.mediaWritesPending())
        return fail("Stop recording and still captures before starting the SD backup.");
    if (mediaDeleteActive_.load() || storagepreroll::prerollActive() || storagePrerollFormatRunning_.load())
        return fail("Media work is running. Start the SD backup when it has finished.");
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        if (mediaSpeedTestRunning_)
            return fail("Start the SD backup when the media speed test has finished.");
    }
    if (!isMountedPath(options_.mediaRoot))
        return fail("Mount the recording drive at " + options_.mediaRoot + " to start the SD backup.");
    std::error_code ec;
    if (!std::filesystem::exists(helper, ec))
        return fail("Install the SD backup helper as in README \xE2\x80\xBA Back up the SD card.");

    if (sdBackupThread_.joinable())
        sdBackupThread_.join();   // the previous run has ended (sdBackupRunning_ is false)
    {
        std::lock_guard<std::mutex> lock(sdBackupMutex_);
        sdBackupState_ = "copy";
        sdBackupDone_ = 0;
        sdBackupTotal_ = 0;
        sdBackupCopyDone_ = sdBackupCopyTotal_ = sdBackupCompressDone_ = sdBackupCompressTotal_ = 0;
        sdBackupCompress_ = compress;
        sdBackupSize_ = 0;
        sdBackupPath_.clear();
        sdBackupError_.clear();
        sdBackupStartedMs_ = sdBackupUnixMs();
        sdBackupStartedSteadyMs_ = trimNowMs();
        sdBackupEndedSteadyMs_ = 0;
    }
    sdBackupCancel_.store(false);
    sdBackupRunning_.store(true);
    // A trim or clip merge in flight ends first; both stay off while sdBackupRunning_ is set.
    waitForMediaTrim("sd_backup", 5000);
    waitForClipMerge("sd_backup", 5000);
    sdBackupThread_ = std::thread(&ApertarCoreApp::runSdBackup, this);
    return true;
}

void ApertarCoreApp::cancelSdBackup()
{
    if (!sdBackupRunning_.load())
        return;
    sdBackupCancel_.store(true);
    if (const pid_t pid = sdBackupPid_.load(); pid > 0)
        ::kill(pid, SIGTERM);
}

void ApertarCoreApp::runSdBackup()
{
    static const char *const helper = "/usr/local/libexec/apertar-sd-backup";
    const std::string mountPoint = options_.mediaRoot;
    bool compress = true;
    {
        std::lock_guard<std::mutex> lock(sdBackupMutex_);
        compress = sdBackupCompress_;
    }
    std::cerr << "ApertarCore SD backup: start " << mountPoint << (compress ? "" : " (no compression)") << "\n";

    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    pid_t pid = -1;
    if (::pipe(outPipe) == 0 && ::pipe(errPipe) == 0)
        pid = ::fork();
    if (pid < 0) {
        for (int fd : {outPipe[0], outPipe[1], errPipe[0], errPipe[1]})
            if (fd >= 0)
                ::close(fd);
        std::lock_guard<std::mutex> lock(sdBackupMutex_);
        sdBackupState_ = "failed";
        sdBackupError_ = "The SD backup could not start.";
        sdBackupEndedSteadyMs_ = trimNowMs();
        sdBackupRunning_.store(false);
        return;
    }
    if (pid == 0) {
        ::dup2(outPipe[1], STDOUT_FILENO);
        ::dup2(errPipe[1], STDERR_FILENO);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        ::close(errPipe[0]);
        ::close(errPipe[1]);
        if (compress)
            ::execl("/usr/bin/sudo", "sudo", "-n", helper, mountPoint.c_str(), static_cast<char *>(nullptr));
        else
            ::execl("/usr/bin/sudo", "sudo", "-n", helper, mountPoint.c_str(), "--no-compress", static_cast<char *>(nullptr));
        ::_exit(127);
    }
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    sdBackupPid_.store(pid);
    if (sdBackupCancel_.load())   // cancel came before the pid was published
        ::kill(pid, SIGTERM);

    std::string outBuffer, errBuffer;
    std::deque<std::string> errLines;
    std::string donePath;
    uint64_t doneSize = 0;
    bool sawDone = false;

    auto handleOutLine = [&](const std::string &line) {
        std::lock_guard<std::mutex> lock(sdBackupMutex_);
        unsigned long long a = 0, b = 0;
        char pathText[1024];
        if (std::sscanf(line.c_str(), "phase copy %llu", &a) == 1) {
            sdBackupState_ = "copy";
            sdBackupTotal_ = a;
            sdBackupDone_ = 0;
            sdBackupCopyTotal_ = a;
            sdBackupCopyDone_ = 0;
        } else if (line == "phase shrink") {
            sdBackupState_ = "shrink";
            sdBackupCopyDone_ = sdBackupCopyTotal_;   // the copy is complete when the shrink starts
            sdBackupDone_ = 0;
            sdBackupTotal_ = 0;
        } else if (std::sscanf(line.c_str(), "phase compress %llu", &a) == 1) {
            sdBackupState_ = "compress";
            sdBackupCopyDone_ = sdBackupCopyTotal_;
            sdBackupTotal_ = a;
            sdBackupDone_ = 0;
            sdBackupCompressTotal_ = a;
            sdBackupCompressDone_ = 0;
        } else if (std::sscanf(line.c_str(), "progress %llu", &a) == 1) {
            sdBackupDone_ = a;
            if (sdBackupState_ == "copy")
                sdBackupCopyDone_ = a;
            else if (sdBackupState_ == "compress")
                sdBackupCompressDone_ = a;
        } else if (std::sscanf(line.c_str(), "done %1023s %llu", pathText, &b) == 2) {
            sawDone = true;
            donePath = pathText;
            doneSize = b;
        }
    };
    auto handleErrLine = [&](const std::string &line) {
        if (line.empty())
            return;
        errLines.push_back(line);
        while (errLines.size() > 4)
            errLines.pop_front();
        std::cerr << "ApertarCore SD backup: " << line << "\n";
    };
    // True while the pipe stays open.
    auto drain = [&](int fd, std::string &buffer, const auto &onLine) {
        char chunk[1024];
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            buffer.append(chunk, static_cast<size_t>(n));
            size_t eol;
            while ((eol = buffer.find('\n')) != std::string::npos) {
                onLine(buffer.substr(0, eol));
                buffer.erase(0, eol + 1);
            }
            return true;
        }
        return n < 0 && (errno == EINTR || errno == EAGAIN);
    };

    bool outOpen = true, errOpen = true;
    while (outOpen || errOpen) {
        struct pollfd fds[2];
        nfds_t count = 0;
        int outIndex = -1, errIndex = -1;
        if (outOpen) {
            fds[count] = {outPipe[0], POLLIN, 0};
            outIndex = static_cast<int>(count++);
        }
        if (errOpen) {
            fds[count] = {errPipe[0], POLLIN, 0};
            errIndex = static_cast<int>(count++);
        }
        if (::poll(fds, count, 1000) < 0 && errno != EINTR)
            break;
        if (outIndex >= 0 && (fds[outIndex].revents & (POLLIN | POLLHUP | POLLERR)) &&
            !drain(outPipe[0], outBuffer, handleOutLine))
            outOpen = false;
        if (errIndex >= 0 && (fds[errIndex].revents & (POLLIN | POLLHUP | POLLERR)) &&
            !drain(errPipe[0], errBuffer, handleErrLine))
            errOpen = false;
    }
    ::close(outPipe[0]);
    ::close(errPipe[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    sdBackupPid_.store(0);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    const bool cancelled = sdBackupCancel_.load() || code == 7;

    std::string tail;
    for (const std::string &line : errLines) {
        static const std::string prefix = "apertar-sd-backup: ";
        const std::string text = line.compare(0, prefix.size(), prefix) == 0 ? line.substr(prefix.size()) : line;
        tail += (tail.empty() ? "" : " ") + text;
    }

    std::string finalState;
    {
        std::lock_guard<std::mutex> lock(sdBackupMutex_);
        if (code == 0 && sawDone) {
            sdBackupState_ = "done";
            sdBackupPath_ = donePath;
            sdBackupSize_ = doneSize;
            sdBackupDone_ = sdBackupTotal_;
            sdBackupCopyDone_ = sdBackupCopyTotal_;
            sdBackupCompressDone_ = sdBackupCompressTotal_;
        } else if (cancelled) {
            sdBackupState_ = "cancelled";
        } else {
            sdBackupState_ = "failed";
            sdBackupError_ = sdBackupErrorText(code, tail);
        }
        sdBackupEndedSteadyMs_ = trimNowMs();
        finalState = sdBackupState_;
    }
    std::cerr << "ApertarCore SD backup: end code=" << code << " state=" << finalState << "\n";
    sdBackupLatestScanMs_.store(0);   // the next get_state looks for the new image
    sdBackupRunning_.store(false);
}

// The newest image on the recording drive, from a cache that is renewed every few seconds and after a backup ends.
std::string ApertarCoreApp::sdBackupLatestImageJson() const
{
    const int64_t now = trimNowMs();
    const int64_t scanned = sdBackupLatestScanMs_.load();
    std::lock_guard<std::mutex> lock(sdBackupLatestMutex_);
    if (scanned == 0 || now - scanned > 5000 || now < scanned) {
        sdBackupLatestJson_ = "null";
        if (!sdBackupRunning_.load() && isMountedPath(options_.mediaRoot)) {
            const auto images = listSdBackupImages(std::filesystem::path(options_.mediaRoot));
            if (!images.empty())
                sdBackupLatestJson_ = "{\"name\":\"" + escapeJson(images.front().first) + "\",\"size\":" +
                                      std::to_string(images.front().second) + "}";
        }
        sdBackupLatestScanMs_.store(now);
    }
    return sdBackupLatestJson_;
}

// The "sd_backup" object of get_state.
std::string ApertarCoreApp::sdBackupStateJson() const
{
    const std::string latestImage = sdBackupLatestImageJson();   // before sdBackupMutex_: it takes its own lock
    std::lock_guard<std::mutex> lock(sdBackupMutex_);
    int64_t elapsedMs = 0;
    if (sdBackupStartedSteadyMs_ > 0)
        elapsedMs = (sdBackupEndedSteadyMs_ > 0 ? sdBackupEndedSteadyMs_ : trimNowMs()) - sdBackupStartedSteadyMs_;
    std::ostringstream out;
    out << "{\"state\":\"" << sdBackupState_ << "\""
        << ",\"bytes_done\":" << sdBackupDone_
        << ",\"bytes_total\":" << sdBackupTotal_
        << ",\"started_ms\":" << sdBackupStartedMs_
        << ",\"elapsed_ms\":" << elapsedMs
        << ",\"path\":\"" << escapeJson(sdBackupPath_) << "\""
        << ",\"size\":" << sdBackupSize_
        << ",\"copy_done\":" << sdBackupCopyDone_
        << ",\"copy_total\":" << sdBackupCopyTotal_
        << ",\"compress_done\":" << sdBackupCompressDone_
        << ",\"compress_total\":" << sdBackupCompressTotal_
        << ",\"compress\":" << (sdBackupCompress_ ? "true" : "false")
        << ",\"latest_image\":" << latestImage
        << ",\"error\":\"" << escapeJson(sdBackupError_) << "\"}";
    return out.str();
}

void ApertarCoreApp::stopSdBackup()
{
    sdBackupCancel_.store(true);
    if (const pid_t pid = sdBackupPid_.load(); pid > 0)
        ::kill(pid, SIGTERM);
    if (sdBackupThread_.joinable())
        sdBackupThread_.join();
}

// ---- Merge worker for split clips ---------------------------------------------------------------------------------
// A take recorded with [storage] frames_per_folder=N keeps its frames in <clip>/part_NNN/ and a .parts marker in the
// clip root. Resolve and Premiere import one folder as one clip, so this worker moves the frames back into the root
// while the camera is idle: oldest clip first, part_000 first, frame order, so a half-merged clip is always a flat
// prefix plus intact parts (clipmerge::prefixInvariant) and a power cut leaves a state the next scan continues from.
// Every rename into the root walks the root's entries (exFAT), so a clip of N frames costs about 158 ns x N^2
// (probe-exfat-dir.md: ~5 min for 45,000): never during a take. [storage] clip_merge=off or APERTAR_CLIP_MERGE=0
// leaves clips split (the NVMe campaign does, for its A/B).

namespace {
int64_t clipMergeNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void fsyncFolder(const std::filesystem::path &dir)
{
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}
// rename without replacing an existing target (exFAT supports RENAME_NOREPLACE); 0 or errno.
int renameNoReplace(const std::filesystem::path &from, const std::filesystem::path &to)
{
#if defined(SYS_renameat2)
    constexpr unsigned kRenameNoReplace = 1u;   // RENAME_NOREPLACE
    if (::syscall(SYS_renameat2, AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), kRenameNoReplace) == 0)
        return 0;
    return errno;
#else
    struct stat st {};
    if (::lstat(to.c_str(), &st) == 0)
        return EEXIST;
    return ::rename(from.c_str(), to.c_str()) == 0 ? 0 : errno;
#endif
}
clipmerge::Listing listClip(const std::filesystem::path &clip, std::error_code &ec)
{
    clipmerge::Listing listing;
    for (const auto &entry : std::filesystem::directory_iterator(clip, ec)) {
        const std::string name = entry.path().filename().string();
        std::error_code typeEc;
        if (entry.is_directory(typeEc) && framepath::isPartDirName(name)) {
            std::vector<std::string> files;
            std::error_code partEc;
            for (const auto &file : std::filesystem::directory_iterator(entry.path(), partEc))
                files.push_back(file.path().filename().string());
            if (partEc) {
                ec = partEc;
                return listing;
            }
            listing.parts.emplace_back(name, std::move(files));
        } else if (name == framepath::kMarkerName) {
            listing.hasMarker = true;
        } else if (entry.is_regular_file(typeEc)) {
            listing.rootFiles.push_back(name);
        }
    }
    return listing;
}

// A split clip's frames: in its root (merged) and in its part folders (left). Reads the root and the first and last
// part: parts merge in order, so the ones between are full (frames_per_folder from .parts; all of them are read when
// the marker gives no number).
struct SplitClipCount { uint64_t inRoot = 0; uint64_t inParts = 0; };
SplitClipCount countSplitClip(const std::filesystem::path &clip)
{
    SplitClipCount out;
    uint64_t perFolder = 0;
    {
        std::ifstream marker(clip / framepath::kMarkerName);
        std::string line;
        while (std::getline(marker, line))
            if (line.rfind("frames_per_folder=", 0) == 0)
                perFolder = std::strtoull(line.c_str() + 18, nullptr, 10);
    }
    std::vector<std::string> parts;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(clip, ec)) {
        const std::string name = entry.path().filename().string();
        std::error_code typeEc;
        if (entry.is_directory(typeEc) && framepath::isPartDirName(name))
            parts.push_back(name);
        else if (entry.is_regular_file(typeEc) && clipmerge::detail::isDng(name))
            ++out.inRoot;
    }
    std::sort(parts.begin(), parts.end(), clipmerge::detail::partLess);
    const auto dngsIn = [&clip](const std::string &part) {
        uint64_t n = 0;
        std::error_code partEc;
        for (const auto &file : std::filesystem::directory_iterator(clip / part, partEc))
            if (clipmerge::detail::isDng(file.path().filename().string())) ++n;
        return n;
    };
    for (size_t i = 0; i < parts.size(); ++i) {
        const bool edge = i == 0 || i + 1 == parts.size();
        out.inParts += (edge || perFolder == 0) ? dngsIn(parts[i]) : perFolder;
    }
    return out;
}
}  // namespace

// Only requests a scan; the worker does it. Repeated requests coalesce.
void ApertarCoreApp::clipMerge(const std::string &reason)
{
    if (!clipMergeWorkerRunning_.load())
        return;
    {
        std::lock_guard<std::mutex> lock(clipMergeMutex_);
        clipMergeRequested_ = true;
        clipMergeReason_ = reason;
    }
    clipMergeCv_.notify_all();
}

// True when a rename may run now. Takes no lock the command path holds (mediaTrimMutex_ is only ever held briefly).
bool ApertarCoreApp::clipMergeMayRun(std::string *why) const
{
    const auto no = [&](const char *reason) {
        if (why) *why = reason;
        return false;
    };
    if (!bufferbudget::clipMergeRequest().load(std::memory_order_acquire)) return no("switched off");
    if (camera_.isRecording()) return no("recording");
    if (storagepreroll::prerollActive()) return no("pre-roll");
    if (bufferbudget::safetyStopState().active.load(std::memory_order_acquire)) return no("safety-stop flush");
    if (soundRecordingActive()) return no("sound recording");
    if (camera_.timelapseActive()) return no("timelapse");
    if (camera_.mediaWritesPending()) return no("writes pending");
    if (cam1HoldsMedium()) return no("CAM1");
    if (mediaDeleteActive_.load()) return no("media delete");
    if (sdBackupRunning_.load()) return no("SD backup");
    if (camera_.state() == CameraState::Standby) return no("standby");
    if (clipMergeNowMs() < clipMergeBlockUntilMs_.load()) return no("recording");   // a take or media action is starting
    if (!mediaSnapshot().mounted()) return no("media not mounted");
    {
        std::lock_guard<std::mutex> lock(mediaTrimMutex_);
        if (mediaTrimBusy_) return no("trim running");
    }
    {
        std::lock_guard<std::mutex> lock(mediaSpeedMutex_);
        if (mediaSpeedTestRunning_) return no("media speed test");
    }
    return true;
}

void ApertarCoreApp::runClipMerge()
{
    ::setpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)), 10);
    bool wasRecording = false;
    while (clipMergeWorkerRunning_.load()) {
        std::string reason;
        {
            std::unique_lock<std::mutex> lock(clipMergeMutex_);
            // Woken by a request, or every 2 s to notice a take's end (any stop path: button, safety stop, failure).
            clipMergeCv_.wait_for(lock, std::chrono::seconds(2),
                                  [this] { return clipMergeRequested_ || !clipMergeWorkerRunning_.load(); });
            if (!clipMergeWorkerRunning_.load())
                break;
            const bool recording = camera_.isRecording();
            if (!clipMergeRequested_ && wasRecording && !recording) {
                clipMergeRequested_ = true;
                clipMergeReason_ = "take";
            }
            wasRecording = recording;
            if (!clipMergeRequested_)
                continue;
            clipMergeRequested_ = false;
            reason = clipMergeReason_;
        }
        if (!bufferbudget::clipMergeRequest().load() || !mediaSnapshot().mounted())
            continue;

        // The clips with a .parts marker, oldest first (folder time, then name: clip numbers restart with each date).
        const std::filesystem::path root(options_.mediaRoot);
        std::vector<std::pair<int64_t, std::filesystem::path>> clips;
        std::error_code ec;
        for (const auto &entry : std::filesystem::directory_iterator(root, ec)) {
            std::error_code e2;
            if (!entry.is_directory(e2) || !std::filesystem::exists(entry.path() / framepath::kMarkerName, e2))
                continue;
            struct stat st {};
            const int64_t mtime = ::stat(entry.path().c_str(), &st) == 0 ? int64_t(st.st_mtim.tv_sec) : 0;
            clips.emplace_back(mtime, entry.path());
        }
        std::sort(clips.begin(), clips.end());
        clipMergePending_.store(static_cast<unsigned>(clips.size()));
        std::vector<ClipMergeCount> queue;
        for (const auto &clip : clips) {
            const SplitClipCount count = countSplitClip(clip.second);
            queue.push_back({clip.second.filename().string(), count.inRoot, count.inRoot + count.inParts});
        }
        {
            std::lock_guard<std::mutex> lock(clipMergeMutex_);
            clipMergeQueue_ = std::move(queue);
            clipMergeQueueIndex_ = 0;
        }
        if (clips.empty())
            continue;
        std::cerr << "ApertarCore clip merge: scan (" << reason << ") pending=" << clips.size() << "\n";
        bool shutdown = false;
        for (const auto &clip : clips) {
            const ClipMergeOutcome outcome = mergeSplitClip(clip.second);
            if (outcome == ClipMergeOutcome::Shutdown) {
                shutdown = true;
                break;
            }
            if (outcome == ClipMergeOutcome::Done && clipMergePending_.load() > 0)
                clipMergePending_.fetch_sub(1);
            if (!bufferbudget::clipMergeRequest().load())
                break;
        }
        {
            // The scan is through: nothing is being merged now (a stopped clip still counts in clip_merge_pending).
            std::lock_guard<std::mutex> lock(clipMergeMutex_);
            clipMergeQueue_.clear();
            clipMergeQueueIndex_ = 0;
            clipMergePaused_.clear();
        }
        clipMergeClipDone_.store(0);
        clipMergeClipTotal_.store(0);
        if (shutdown)
            break;
    }
}

// One clip, start to end (or to a stop). Waits, without renaming, while clipMergeMayRun() says no.
ApertarCoreApp::ClipMergeOutcome ApertarCoreApp::mergeSplitClip(const std::filesystem::path &clip)
{
    const std::string name = clip.filename().string();
    const auto stopped = [&](const std::string &why) {
        std::cerr << "ApertarCore clip merge: stopped (" << why << ") " << name << "\n";
        std::lock_guard<std::mutex> lock(clipMergeMutex_);
        clipMergeActive_.clear();
        clipMergePaused_.clear();
        clipMergeLast_ = name + ": stopped (" + why + ")";
        return ClipMergeOutcome::Stopped;
    };
    std::error_code ec;
    const clipmerge::Listing listing = listClip(clip, ec);
    if (ec)
        return stopped("could not read the folder: " + ec.message());
    if (!clipmerge::prefixInvariant(listing))
        return stopped("frames out of order; run tools/flatten_clip.py");
    const clipmerge::Plan plan = clipmerge::plan(listing);
    if (plan.nothingToDo)
        return ClipMergeOutcome::Done;
    {
        std::lock_guard<std::mutex> lock(clipMergeMutex_);
        clipMergeActive_ = name;
        clipMergePaused_.clear();
        for (size_t q = 0; q < clipMergeQueue_.size(); ++q)
            if (clipMergeQueue_[q].name == name) clipMergeQueueIndex_ = q;
    }
    {
        const uint64_t inRoot = static_cast<uint64_t>(std::count_if(listing.rootFiles.begin(), listing.rootFiles.end(),
                                                                    [](const std::string &f) { return clipmerge::detail::isDng(f); }));
        clipMergeClipDone_.store(inRoot);
        clipMergeClipTotal_.store(inRoot + plan.steps.size());
        clipMergeRunRenames_.store(0);
        clipMergeRunRenameNs_.store(0);
    }
    std::cerr << "ApertarCore clip merge: start " << name << " files=" << plan.steps.size() << " parts=" << listing.parts.size()
              << (plan.conflict ? " (stops before " + plan.conflictName + ": already in the clip root)" : std::string()) << "\n";
    const auto started = std::chrono::steady_clock::now();
    uint64_t renameNs = 0;
    size_t done = 0;
    bool paused = false;
    for (size_t i = 0; i < plan.steps.size(); ++i) {
        const clipmerge::Step &step = plan.steps[i];
        // Re-checked before every rename; the flag is set first so waitForClipMerge sees it or this sees the block.
        for (;;) {
            if (!clipMergeWorkerRunning_.load())
                return ClipMergeOutcome::Shutdown;
            clipMergeRenaming_.store(true);
            std::string why;
            if (clipMergeMayRun(&why))
                break;
            endClipMergeRename();
            if (why == "switched off" || why == "media not mounted")
                return stopped(why);
            if (!paused) {
                paused = true;
                std::cerr << "ApertarCore clip merge: paused (" << why << ") " << name << " at " << done << "/" << plan.steps.size() << "\n";
            }
            std::unique_lock<std::mutex> lock(clipMergeMutex_);
            clipMergePaused_ = why;
            // The clip list was read before this pause, and the worker's 2-s take check does not run until the scan ends: a take
            // recorded now would stay split until the next trigger. Ask for one more scan once this one is through.
            clipMergeRequested_ = true;
            clipMergeReason_ = "after pause";
            clipMergeCv_.wait_for(lock, std::chrono::milliseconds(100), [this] { return !clipMergeWorkerRunning_.load(); });
        }
        if (paused) {
            paused = false;
            {
                std::lock_guard<std::mutex> lock(clipMergeMutex_);
                clipMergePaused_.clear();
            }
            std::cerr << "ApertarCore clip merge: resumed " << name << " at " << done << "/" << plan.steps.size() << "\n";
        }
        std::error_code existsEc;
        if (!std::filesystem::exists(clip, existsEc)) {
            endClipMergeRename();
            return stopped("deleted");
        }
        const auto t0 = std::chrono::steady_clock::now();
        const int err = renameNoReplace(clip / step.partDir / step.name, clip / step.name);
        renameNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        endClipMergeRename();
        if (err != 0) {
            if (!std::filesystem::exists(clip, existsEc))
                return stopped("deleted");
            return stopped(std::string(err == EEXIST ? "already in the clip root: " : "rename failed: ") + step.name +
                           (err == EEXIST ? "" : std::string(" ") + std::strerror(err)));
        }
        ++done;
        clipMergeClipDone_.fetch_add(1, std::memory_order_relaxed);
        clipMergeRunRenames_.fetch_add(1, std::memory_order_relaxed);
        clipMergeRunRenameNs_.store(renameNs, std::memory_order_relaxed);
        // A part whose last frame just moved goes at once; the root is fsynced every 1000 renames.
        const bool lastOfPart = i + 1 == plan.steps.size() || plan.steps[i + 1].partDir != step.partDir;
        if (lastOfPart && std::find(plan.removeAfterSteps.begin(), plan.removeAfterSteps.end(), step.partDir) != plan.removeAfterSteps.end())
            std::filesystem::remove(clip / step.partDir, existsEc);
        if (done % 1000 == 0)
            fsyncFolder(clip);
        if (done % 5000 == 0) {
            // std::cerr is shared: leave its float format as found, or every later double on it prints fixed.
            const std::ios_base::fmtflags flags = std::cerr.flags();
            const std::streamsize precision = std::cerr.precision();
            std::cerr << "ApertarCore clip merge: " << name << " " << done << "/" << plan.steps.size() << " per_file_ms="
                      << std::fixed << std::setprecision(2) << (renameNs / 1e6) / done << std::defaultfloat << "\n";
            std::cerr.flags(flags);
            std::cerr.precision(precision);
        }
    }
    for (const std::string &part : plan.emptyPartsToRemove)
        std::filesystem::remove(clip / part, ec);
    fsyncFolder(clip);
    if (plan.conflict)
        return stopped("already in the clip root: " + plan.conflictName + "; run tools/flatten_clip.py");
    if (plan.removeMarker) {
        std::filesystem::remove(clip / framepath::kMarkerName, ec);
        fsyncFolder(clip);
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    const double perFileMs = done > 0 ? (renameNs / 1e6) / done : 0.0;
    std::ostringstream line;
    line << std::fixed << std::setprecision(1) << name << ": " << done << " files in " << seconds << " s, " << std::setprecision(2)
         << perFileMs << " ms per file";
    const std::ios_base::fmtflags flags = std::cerr.flags();
    const std::streamsize precision = std::cerr.precision();
    std::cerr << "ApertarCore clip merge: done " << name << " files=" << done << " seconds=" << std::fixed << std::setprecision(1)
              << seconds << " per_file_ms=" << std::setprecision(2) << perFileMs << std::defaultfloat
              << (plan.problem.empty() ? std::string() : " (" + plan.problem + ")") << "\n";
    std::cerr.flags(flags);
    std::cerr.precision(precision);
    std::lock_guard<std::mutex> lock(clipMergeMutex_);
    clipMergeActive_.clear();
    clipMergePaused_.clear();
    for (ClipMergeCount &c : clipMergeQueue_)
        if (c.name == name && plan.problem.empty()) c.inRoot = c.total;   // through: the bars stay where they are
    clipMergeLast_ = line.str() + (plan.problem.empty() ? "" : " (" + plan.problem + ")");
    return plan.problem.empty() ? ClipMergeOutcome::Done : ClipMergeOutcome::Stopped;
}

// The rename flag goes down under the mutex, so waitForClipMerge's predicate wait cannot miss the wake.
void ApertarCoreApp::endClipMergeRename()
{
    {
        std::lock_guard<std::mutex> lock(clipMergeMutex_);
        clipMergeRenaming_.store(false);
    }
    clipMergeCv_.notify_all();
}

// A take, a still, a time-lapse, a media action or a delete must not overlap a rename: block new renames for blockMs
// and wait for the one in flight (one rename: well under 100 ms even at 60,000 files, probe-exfat-dir.md).
void ApertarCoreApp::waitForClipMerge(const std::string &commandName, int blockMs)
{
    if (!clipMergeWorkerRunning_.load())
        return;
    if (blockMs > 0)
        clipMergeBlockUntilMs_.store(clipMergeNowMs() + blockMs);
    std::unique_lock<std::mutex> lock(clipMergeMutex_);
    if (!clipMergeRenaming_.load())
        return;
    if (!clipMergeCv_.wait_for(lock, std::chrono::milliseconds(1000), [this] { return !clipMergeRenaming_.load(); }))
        std::cerr << "ApertarCore clip merge: " << commandName << " waited 1 s for a rename\n";
}

// The merge fields of the state JSON, with a leading comma.
bool ApertarCoreApp::clipMergeIsActive(const std::string &clipName) const
{
    std::lock_guard<std::mutex> lock(clipMergeMutex_);
    return !clipMergeActive_.empty() && clipMergeActive_ == clipName;
}

std::string ApertarCoreApp::clipMergeStateJson() const
{
    std::lock_guard<std::mutex> lock(clipMergeMutex_);
    // Progress: the clips before the one being merged are through, the ones after it have their root's frames done.
    // Time left from the model of probe-exfat-dir.md / clip-split-verify.md: a rename costs a + b x (files already in
    // the root), a = 0.1 ms, b = 0.32 us; a is corrected by this clip's own renames once there are 200 of them.
    const uint64_t clipDone = clipMergeClipDone_.load(std::memory_order_relaxed);
    const uint64_t clipTotal = std::max(clipDone, clipMergeClipTotal_.load(std::memory_order_relaxed));
    const bool merging = !clipMergeActive_.empty() && clipMergeQueueIndex_ < clipMergeQueue_.size();
    const double b = 0.32e-6;
    double a = 1.0e-4;
    const uint64_t runRenames = clipMergeRunRenames_.load(std::memory_order_relaxed);
    if (merging && runRenames >= 200 && clipDone >= runRenames) {
        const double meanInRoot = double(clipDone) - double(runRenames) / 2.0;
        a = std::max(2.0e-5, double(clipMergeRunRenameNs_.load(std::memory_order_relaxed)) / 1e9 / double(runRenames) - b * meanInRoot);
    }
    const auto cost = [&](uint64_t inRoot, uint64_t total) {
        const double r = double(inRoot), t = double(std::max(inRoot, total));
        return (t - r) * a + b * (t * t - r * r) / 2.0;
    };
    uint64_t allDone = 0, allTotal = 0, clipsLeft = 0;
    double etaS = 0.0;
    for (size_t q = 0; q < clipMergeQueue_.size(); ++q) {
        const ClipMergeCount &c = clipMergeQueue_[q];
        allTotal += c.total;
        if (merging && q < clipMergeQueueIndex_) {
            allDone += c.total;
        } else if (merging && q == clipMergeQueueIndex_) {
            allDone += std::min(clipDone, c.total);
            etaS += cost(clipDone, clipTotal);
            ++clipsLeft;
        } else {
            allDone += c.inRoot;
            etaS += cost(c.inRoot, c.total);
            ++clipsLeft;
        }
    }
    return ",\"clip_merge_pending\":" + std::to_string(clipMergePending_.load()) +
        ",\"clip_merge_active\":\"" + escapeJson(clipMergeActive_) + "\"" +
        ",\"clip_merge_last\":\"" + escapeJson(clipMergeLast_) + "\"" +
        ",\"clip_merge_paused\":\"" + escapeJson(clipMergePaused_) + "\"" +
        ",\"clip_merge_clip_done\":" + std::to_string(merging ? clipDone : 0) +
        ",\"clip_merge_clip_total\":" + std::to_string(merging ? clipTotal : 0) +
        ",\"clip_merge_all_done\":" + std::to_string(std::min(allDone, allTotal)) +
        ",\"clip_merge_all_total\":" + std::to_string(allTotal) +
        ",\"clip_merge_all_clips\":" + std::to_string(clipsLeft) +
        ",\"clip_merge_eta_s\":" + std::to_string(static_cast<uint64_t>(etaS + 0.5));
}

void ApertarCoreApp::stopClipMerge()
{
    clipMergeWorkerRunning_.store(false);
    {
        std::lock_guard<std::mutex> lock(clipMergeMutex_);
    }
    clipMergeCv_.notify_all();
    if (clipMergeThread_.joinable())
        clipMergeThread_.join();
}

// A take, a still, a time-lapse or a media action (format, eject, mount, speed test) must not overlap a trim.
// Blocks new trims for blockMs, waits at most 2 s for a running one, then ends the helper and goes on.
// handleCommand holds commandMutex_ here; the worker never takes it, and mediaTrimMutex_ is released while waiting.
void ApertarCoreApp::waitForMediaTrim(const std::string &commandName, int blockMs)
{
    if ((mediaTrimEnvOff() || !mediaTrimSetting_.load()) || !mediaTrimWorkerRunning_.load())
        return;
    mediaTrimBlockUntilMs_.store(trimNowMs() + blockMs);
    std::unique_lock<std::mutex> lock(mediaTrimMutex_);
    if (!mediaTrimBusy_)
        return;
    const int64_t startMs = trimNowMs();
    if (mediaTrimCv_.wait_for(lock, std::chrono::seconds(2), [this] { return !mediaTrimBusy_; })) {
        std::cerr << "ApertarCore media: " << commandName << " waited " << (trimNowMs() - startMs)
                  << " ms for a running trim to finish\n";
        return;
    }
    mediaTrimKilled_.store(true);
    if (const pid_t pid = mediaTrimPid_.load(); pid > 0)
        ::kill(pid, SIGTERM);
    if (!mediaTrimCv_.wait_for(lock, std::chrono::milliseconds(1000), [this] { return !mediaTrimBusy_; })) {
        if (const pid_t pid = mediaTrimPid_.load(); pid > 0)
            ::kill(pid, SIGKILL);
        mediaTrimCv_.wait_for(lock, std::chrono::milliseconds(500), [this] { return !mediaTrimBusy_; });
    }
    std::cerr << "ApertarCore media: " << commandName << " ended a trim that ran longer than 2 s\n";
}

// The Raspberry Pi GPIO buttons as the Controls page shows them: the file's settings, and what is really there: the
// chip, whether Core's GPIO input runs, and who holds each header line (read-only line info; nothing is requested).
std::string ApertarCoreApp::gpioPeripheralJson(const hwconf::Document &doc)
{
    const bool fileOn = hwconf::sectionOn(doc, "gpio_buttons");
    const bool coreOn = gpioInput_.enabled();
    const std::string error = gpioInput_.lastError();
    std::string state = "running";
    std::string detail;
    if (!fileOn && !coreOn) {
        state = "off";
        detail = "Switched off in the file.";
    } else if (fileOn != coreOn) {
        state = "restart";
        detail = fileOn ? "Switched on in the file; Core starts the buttons in a moment."
                        : "Switched off in the file; Core stops the buttons in a moment.";
    } else if (!error.empty()) {
        state = "error";
        detail = error;
    }

    // The header's GPIOs are lines 0 to 27; another chip's lines are all its own.
    const std::string chipSetting = hwconf::gpioInputChip(doc);
    const std::string chipPath = chipSetting == "auto" ? hardware::headerGpioChipPath() : chipSetting;
    const hardware::GpioChipInfo chip = chipPath.empty() ? hardware::GpioChipInfo{}
        : hardware::readGpioChipInfo(chipPath, chipSetting == "auto" ? 28 : 64);
    if (state == "running")
        detail = "Core reads the buttons on " + (chip.ok ? chip.path + " (" + chip.label + ")" : chipSetting) + ".";

    std::ostringstream out;
    out << "{\"id\":\"gpio_buttons\",\"section\":\"gpio_buttons\",\"title\":\"Raspberry Pi GPIO\""
        << ",\"settings\":" << hwconf::peripheralSettingsJson(doc, "gpio_buttons")
        << ",\"status\":{\"state\":\"" << state << "\",\"detail\":\"" << escapeJson(detail) << "\""
        << ",\"chip\":{\"ok\":" << (chip.ok ? "true" : "false") << ",\"path\":\"" << escapeJson(chip.path) << "\""
        << ",\"label\":\"" << escapeJson(chip.label) << "\",\"lines\":" << chip.lines
        << ",\"error\":\"" << escapeJson(chipPath.empty() ? std::string("No GPIO chip found.") : chip.error) << "\"}"
        << ",\"pins\":[";
    bool first = true;
    for (const auto &line : chip.lineInfo) {
        if (!line.used)
            continue;
        out << (first ? "" : ",") << "{\"pin\":" << line.offset << ",\"consumer\":\"" << escapeJson(line.consumer) << "\""
            << ",\"core\":" << (line.consumer.rfind("apertar", 0) == 0 ? "true" : "false")
            << ",\"output\":" << (line.output ? "true" : "false") << "}";
        first = false;
    }
    out << "]}}";
    return out.str();
}

// An I2C peripheral as the Controls page shows it: its settings, and whether it is there. A device Core's driver runs
// is reported by that driver (a probe in the middle of its polls could disturb it); any other is probed once at the
// file's bus and address.
std::string ApertarCoreApp::i2cPeripheralJson(const hwconf::Document &doc, const std::string &section, const std::string &title,
                                             int defaultAddress, bool coreOn, const std::string &error)
{
    const bool present = hwconf::hasSection(doc, section);
    const bool fileOn = hwconf::sectionOn(doc, section);
    const auto busValue = hwconf::integer(hwconf::effectiveValue(doc, section, "bus").value_or("1"));
    const auto addressValue = hwconf::integer(hwconf::effectiveValue(doc, section, "address").value_or(""));
    const int bus = busValue ? static_cast<int>(*busValue) : 1;
    const int address = addressValue ? static_cast<int>(*addressValue) : defaultAddress;
    const std::string where = "bus " + std::to_string(bus) + " at " + hwconf::hex(address);
    std::string state;
    std::string detail;
    if (coreOn) {
        state = error.empty() ? "running" : "error";
        detail = error.empty() ? "Core reads it on " + where + "." : error;
        if (!fileOn) {
            state = "restart";
            detail = "Switched off in the file; Core stops it in a moment.";
        }
    } else {
        const hardware::I2cProbe probe = hardware::probeI2cAddress(bus, address);
        if (probe.found) {
            state = fileOn ? "restart" : "found";
            detail = fileOn ? "Found on " + where + " and switched on in the file; Core starts it in a moment."
                            : "Found on " + where + ", switched off.";
            if (probe.kernelDriver)
                detail += " A kernel driver holds this address.";
        } else {
            state = "missing";
            detail = probe.busExists ? "Not found on " + where + "." : probe.error;
        }
    }
    std::ostringstream out;
    out << "{\"id\":\"" << section << "\",\"section\":\"" << section << "\",\"title\":\"" << escapeJson(title) << "\""
        << ",\"in_file\":" << (present ? "true" : "false")
        << ",\"settings\":" << hwconf::peripheralSettingsJson(doc, section)
        << ",\"status\":{\"state\":\"" << state << "\",\"detail\":\"" << escapeJson(detail) << "\""
        << ",\"bus\":" << bus << ",\"address\":\"" << hwconf::hex(address) << "\"}}";
    return out.str();
}

// The NVMe drive on PCIe, as the CFexpress hat card shows it: "Corsair MP600 MINI, 1.0 TB, 8.0 GT/s PCIe x1", or "".
static std::string nvmeDriveSummary()
{
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/sys/class/nvme", error)) {
        const std::filesystem::path dir = entry.path();
        if (trimAscii(readTextFileRaw(dir / "transport")) != "pcie")
            continue;
        std::string out = trimAscii(readTextFileRaw(dir / "model"));
        const std::string sectors = trimAscii(readTextFileRaw("/sys/block/" + dir.filename().string() + "n1/size"));
        if (!sectors.empty() && hwconf::allDigits(sectors)) {
            const double gb = std::stod(sectors) * 512.0 / 1e9;
            char size[32];
            std::snprintf(size, sizeof(size), gb >= 1000.0 ? "%.1f TB" : "%.0f GB", gb >= 1000.0 ? gb / 1000.0 : gb);
            out += std::string(out.empty() ? "" : ", ") + size;
        }
        const std::string speed = trimAscii(readTextFileRaw(dir / "device" / "current_link_speed"));
        const std::string width = trimAscii(readTextFileRaw(dir / "device" / "current_link_width"));
        if (!speed.empty())
            out += ", " + speed + (width.empty() ? "" : " x" + width);
        return out;
    }
    return {};
}

// The CFexpress hat as the Hardware card shows it: its settings, whether its status byte answers, and the card in the
// slot. The automounter polls the same byte every 100 ms; single-byte reads do not disturb it (CfeHat.hpp).
static std::string cfeHatPeripheralJson(const hwconf::Document &doc, const std::string &mediaRoot)
{
    CfeHatConfig config;
    config.enabled = true;   // read even when switched off in the file, to say whether it is there
    if (const auto bus = hwconf::integer(hwconf::effectiveValue(doc, "cfexpress_hat", "bus").value_or("10")))
        config.bus = static_cast<int>(*bus);
    if (const auto address = hwconf::integer(hwconf::effectiveValue(doc, "cfexpress_hat", "address").value_or("0x34")))
        config.address = static_cast<int>(*address);
    const bool fileOn = hwconf::sectionOn(doc, "cfexpress_hat");
    const std::string where = "bus " + std::to_string(config.bus) + " at " + hwconf::hex(config.address);
    std::string state;
    std::string detail;
    const hardware::I2cProbe probe = hardware::probeI2cAddress(config.bus, config.address);
    if (!probe.found) {
        state = "missing";
        detail = probe.busExists ? "Not found on " + where + "." : probe.error;
    } else if (!fileOn) {
        state = "found";
        detail = "Found on " + where + ", switched off: eject and the automounter do not watch its slot.";
    } else {
        state = "running";
        CfeHatReader hat(config);
        const CardPresence card = hat.cardPresence();
        const std::string drive = nvmeDriveSummary();
        if (card == CardPresence::Absent)
            detail = "No card in the slot.";
        else
            detail = (card == CardPresence::Present ? "Card in the slot" : "Answers on " + where) +
                (drive.empty() ? std::string(".") : ": " + drive + (isMountedPath(mediaRoot) ? ", mounted at " + mediaRoot : "") + ".");
    }
    std::ostringstream out;
    out << "{\"id\":\"cfexpress_hat\",\"section\":\"cfexpress_hat\",\"title\":\"CFexpress hat\""
        << ",\"in_file\":" << (hwconf::hasSection(doc, "cfexpress_hat") ? "true" : "false")
        << ",\"settings\":" << hwconf::peripheralSettingsJson(doc, "cfexpress_hat")
        << ",\"status\":{\"state\":\"" << state << "\",\"detail\":\"" << escapeJson(detail) << "\""
        << ",\"info\":\"" << escapeJson(state == "running" ? detail : std::string()) << "\""   // shown even when all is well
        << ",\"bus\":" << config.bus << ",\"address\":\"" << hwconf::hex(config.address) << "\"}}";
    return out.str();
}

// T42: the tally LED and the trigger output on the Hardware card: their settings, whether Core drives them, and a
// Test button (test_output).
static std::string outputPeripheralJson(const hwconf::Document &doc, const std::string &section, const std::string &title,
                                        bool coreOn, const std::string &error)
{
    const bool fileOn = hwconf::sectionOn(doc, section);
    std::string state = coreOn ? (error.empty() ? "running" : "error") : "off";
    std::string detail = !error.empty() ? error : coreOn ? "" : "Switched off in the file.";
    if (coreOn != fileOn) {
        state = "restart";
        detail = fileOn ? "Switched on in the file; Core starts it in a moment." : "Switched off in the file; Core stops it in a moment.";
    }
    std::ostringstream out;
    out << "{\"id\":\"" << section << "\",\"section\":\"" << section << "\",\"title\":\"" << escapeJson(title) << "\""
        << ",\"in_file\":" << (hwconf::hasSection(doc, section) ? "true" : "false") << ",\"output\":true"
        << ",\"settings\":" << hwconf::peripheralSettingsJson(doc, section)
        << ",\"status\":{\"state\":\"" << state << "\",\"detail\":\"" << escapeJson(detail) << "\"}}";
    return out.str();
}

// The I2C buses this Pi has, with the adapter's name (/sys/bus/i2c/devices: /sys/class/i2c-adapter is missing on
// this kernel). /dev links such as i2c-6 -> i2c-10 are not listed twice.
static std::string i2cBusesJson()
{
    std::vector<std::pair<int, std::string>> buses;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator("/sys/bus/i2c/devices", error)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("i2c-", 0) != 0 || !hwconf::allDigits(name.substr(4)))
            continue;
        buses.emplace_back(std::stoi(name.substr(4)), trimAscii(readTextFileRaw(entry.path() / "name")));
    }
    std::sort(buses.begin(), buses.end());
    std::ostringstream out;
    out << '[';
    for (size_t i = 0; i < buses.size(); ++i)
        out << (i ? "," : "") << "{\"bus\":" << buses[i].first << ",\"name\":\"" << escapeJson(buses[i].second) << "\"}";
    out << ']';
    return out.str();
}

namespace {

// T39: the driver group a hardware section belongs to. A group stops as a whole before any of it starts again: its
// members share GPIO lines or a chip (a tally on 21 and a button on 20 can swap).
std::string hardwareGroupOf(const std::string &section)
{
    if (section == "gpio_buttons" || section == "gpio_encoders" || section == "gpio_switches" || section == "pcf8574" ||
        section == "trigger_output" || section == "recording_indicator")
        return "GPIO and PCF8574";
    if (section == "neorotary4")
        return "NeoRotary 4";
    if (section == "grove_analog")
        return "Grove ADC";
    if (section == "cfexpress_hat" || section == "storage")
        return "CFexpress hat";
    return {};
}

// The service outside Core that reads a section when it starts.
std::string unitReadingSection(const std::string &section)
{
    if (section == "ina219" || section == "display" || section == "imu" || section == "mpu6050" || section == "bmi160" ||
        section == "bmi270" || section == "icm42688p" || section == "gyro")
        return "apertar-ui-direct";
    if (section == "cfexpress_hat" || section == "storage")
        return "apertar-cfe-automounter";
    if (section == "network")
        return "apertar-network";
    return {};
}

std::string unitWhat(const std::string &unit)
{
    if (unit == "apertar-ui-direct")
        return "The camera screen (battery, display, gyro) reads the file again when it restarts.";
    if (unit == "apertar-cfe-automounter")
        return "Automount reads the CFexpress hat settings again when it restarts.";
    return "The network settings apply when the network service restarts.";
}

// Each section's headers and keys as one string, to see which sections a save changed (comments do not count).
std::map<std::string, std::string> sectionContents(const std::string &text)
{
    std::map<std::string, std::string> out;
    for (const auto &line : hwconf::parse(text).lines) {
        if (line.kind == hwconf::Kind::Section)
            out[line.section] += "[]\n";
        else if (line.kind == hwconf::Kind::Key)
            out[line.section] += line.key + "=" + line.value + "\n";
    }
    return out;
}

uint64_t monotonicMicros()
{
    timespec now {};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1000000ull + static_cast<uint64_t>(now.tv_nsec) / 1000ull;
}

} // namespace

void ApertarCoreApp::wakeControlsWorker()
{
    {
        std::lock_guard<std::mutex> lock(controlsWorkerMutex_);
        controlsWakeRequested_ = true;
    }
    controlsWake_.notify_one();
}

bool ApertarCoreApp::recordingGateActive()
{
    return camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive() || camera_.stillExposureStatus().active ||
           cam1OnlyTakeActive();
}

// T39: one thread applies the hardware file. It wakes on a save, and every 2 s looks for an edit made outside
// (Config, ssh): no command handler waits for it, and it never applies during a take.
void ApertarCoreApp::runControlsWorker()
{
    while (controlsWorkerRunning_.load()) {
        std::string applied;
        {
            std::unique_lock<std::mutex> lock(controlsWorkerMutex_);
            controlsWake_.wait_for(lock, std::chrono::seconds(2),
                                   [this] { return controlsWakeRequested_ || !controlsWorkerRunning_.load(); });
            controlsWakeRequested_ = false;
            applied = appliedHardwareText_;
        }
        if (!controlsWorkerRunning_.load())
            break;
        if (!recordingGateActive())
            lens_.poll();   // a lens that appears gets its stored iris again
        const std::string text = hardware::configStore().currentText();
        if (text == applied)
            continue;
        if (recordingGateActive()) {
            std::lock_guard<std::mutex> lock(controlsWorkerMutex_);
            controlsApplyState_ = "waiting";
            controlsApplyDetail_ = "Saved. Core applies it when the take ends.";
            continue;
        }
        applyHardwareText(text);
    }
}

// Restart only the driver groups whose sections changed: stop every member first, then start in boot order.
// Not under commandMutex_ (a driver's action may be waiting for it while stop() joins that driver's thread); the
// tally re-sync after the joins takes it.
void ApertarCoreApp::applyHardwareText(const std::string &text)
{
    std::string applied;
    {
        std::lock_guard<std::mutex> lock(controlsWorkerMutex_);
        applied = appliedHardwareText_;
        controlsApplyState_ = "applying";
    }
    const auto before = sectionContents(applied);
    const auto after = sectionContents(text);
    std::set<std::string> sections;
    for (const auto &[name, body] : before) sections.insert(name);
    for (const auto &[name, body] : after) sections.insert(name);
    std::set<std::string> groups;
    std::set<std::string> units;
    for (const auto &name : sections) {
        const auto was = before.find(name);
        const auto now = after.find(name);
        if ((was == before.end() ? std::string() : was->second) == (now == after.end() ? std::string() : now->second))
            continue;
        if (const std::string group = hardwareGroupOf(name); !group.empty())
            groups.insert(group);
        if (const std::string unit = unitReadingSection(name); !unit.empty())
            units.insert(unit);
    }
    const auto started = std::chrono::steady_clock::now();
    const bool gpio = groups.count("GPIO and PCF8574") > 0;
    const bool neo = groups.count("NeoRotary 4") > 0;
    const bool grove = groups.count("Grove ADC") > 0;
    if (gpio) {
        pcf8574Input_.stop();
        gpioInput_.stop();
        recordingIndicatorOutput_.stop();
        triggerOutput_.stop();
    }
    if (neo)
        neoRotary4Input_.stop();
    if (grove)
        groveAnalogInput_.stop();
    if (gpio) {
        triggerOutput_.start();
        pcf8574Input_.start();
    }
    if (neo)
        neoRotary4Input_.start();
    if (gpio)
        gpioInput_.start();
    if (grove)
        groveAnalogInput_.start();
    if (gpio) {
        recordingIndicatorOutput_.start();
        std::lock_guard<std::mutex> commandLock(commandMutex_);   // a record_start publishes under this lock
        recordingIndicatorOutput_.setRecordingActive(camera_.isRecording() || soundRecordingActive() || cam1OnlyTakeActive());
        recordingIndicatorOutput_.setStillExposureActive(camera_.stillExposureStatus().active);
    }
    if (groups.count("CFexpress hat"))
        cfeHatGeneration_.fetch_add(1);
    const std::vector<hwconf::Issue> issues = hwconf::validate(text, hardwareConfigFacts());
    controlsErrors_ = controlsErrorCount(issues);
    controlsWarnings_ = issues.size() - controlsErrors_.load();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    std::string names;
    for (const auto &group : groups)
        names += (names.empty() ? "" : ", ") + group;
    {
        std::lock_guard<std::mutex> lock(controlsWorkerMutex_);
        appliedHardwareText_ = text;
        controlsApplyState_ = "applied";
        controlsApplyDetail_ = names.empty() ? "Applied: nothing in Core reads what changed." : "Applied: restarted " + names + " in " + std::to_string(ms) + " ms.";
        for (const auto &unit : units)
            pendingUnitSince_[unit] = monotonicMicros();
    }
    std::cerr << "ApertarCore controls: " << (names.empty() ? std::string("applied; no Core driver reads what changed") : "applied: restarted " + names + " in " + std::to_string(ms) + " ms") << "\n";
    publishEvent("{\"event\":\"controls\",\"applied\":\"" + escapeJson(hardware::configStore().currentRevision()) + "\",\"groups\":\"" +
                 escapeJson(names) + "\",\"controls_errors\":" + std::to_string(controlsErrors_.load()) + ",\"controls_warnings\":" +
                 std::to_string(controlsWarnings_.load()) + "}");
}

// What the page shows after a save: applied, waiting for a take, and which other services still read the old file.
// A pending service clears when systemd says it started after the change.
std::string ApertarCoreApp::controlsApplyJson()
{
    std::map<std::string, uint64_t> pending;
    std::string state;
    std::string detail;
    {
        std::lock_guard<std::mutex> lock(controlsWorkerMutex_);
        pending = pendingUnitSince_;
        state = controlsApplyState_;
        detail = controlsApplyDetail_;
    }
    std::ostringstream out;
    out << "{\"state\":\"" << state << "\",\"detail\":\"" << escapeJson(detail) << "\",\"pending\":[";
    bool first = true;
    for (const auto &[unit, since] : pending) {
        const auto started = runShellCommandCapture("systemctl show -p ActiveEnterTimestampMonotonic --value " + unit + " 2>/dev/null");
        const std::string value = trimAscii(started.output);
        if (!value.empty() && hwconf::allDigits(value) && std::stoull(value) > since) {
            std::lock_guard<std::mutex> lock(controlsWorkerMutex_);
            pendingUnitSince_.erase(unit);
            continue;
        }
        out << (first ? "" : ",") << "{\"unit\":\"" << unit << "\",\"what\":\"" << escapeJson(unitWhat(unit))
            << "\",\"command\":\"sudo systemctl restart " << unit << "\"}";
        first = false;
    }
    out << "]}";
    return out.str();
}

void ApertarCoreApp::noteInputSeen(const std::string &sectionKey)
{
    std::lock_guard<std::mutex> lock(lastInputMutex_);
    lastInput_ = sectionKey;
    ++lastInputSeq_;
    lastInputAt_ = std::chrono::steady_clock::now();
}

// test_input section=<section> key=<key>: run what that key holds in the saved file, as if its pin had moved, through
// the same path as the input threads (standby wake, action sequences). The page can only fire what a control would.
std::string ApertarCoreApp::testInputReply(const ControlCommand &command)
{
    const std::string section = command.string("section").value_or("");
    const std::string key = command.string("key").value_or("");
    const hwconf::Document doc = hwconf::parse(hardware::configStore().info().text);
    for (const hwconf::ControlRow &row : hwconf::controlRows(doc)) {
        if (row.source != section)
            continue;
        for (const hwconf::ControlLine &line : row.lines) {
            if (line.key != key)
                continue;
            if (!hwconf::remoteOnly(row.base) && !hwconf::sectionOn(doc, section))
                return errorReply(command.id, row.title + " is switched off: switch it on and save first.");
            if (line.actions.empty() || (line.actions.size() == 1 && line.actions[0] == "none"))
                return errorReply(command.id, "Nothing is assigned to " + row.title + " " + line.label + ".");
            // A script starts from a physical press only, as in 1.6.0.
            for (const std::string &action : line.actions)
                if (hardware::scriptActionSlot(action) >= 0)
                    return errorReply(command.id, "Scripts run from their button.");
            const bool turn = key.size() > 3 && (key.compare(key.size() - 3, 3, "_cw") == 0 ||
                                                 (key.size() > 4 && key.compare(key.size() - 4, 4, "_ccw") == 0));
            handleHardwareInputAction(line.raw, !turn);   // a turn does not wake from standby, as on the knob
            return okReply(command.id, "\"section\":\"" + escapeJson(section) + "\",\"key\":\"" + escapeJson(key) + "\"");
        }
    }
    return errorReply(command.id, "test_input: no control " + section + " " + key + " in the saved file.");
}

// ---------------------------------------------------------------------------------------------------- M5Stick remotes
// remote_hello: a stick (apertar-remote firmware 2) says who it is and how its battery is. Kept in a table by id, never
// written to the file. The reply tells the stick its name, whether it is in use, its switches and the camera's state.
// Runs before commandMutex_ like test_input: a hello must not wait behind a take's flush.
std::string ApertarCoreApp::remoteHelloReply(const ControlCommand &command)
{
    const std::string id = command.string("id").value_or("");
    if (!remotes::validId(id))
        return errorReply(command.id, "remote_hello needs id= (12 hex digits).");
    auto text = [&](const char *key) { return command.string(key).value_or(""); };
    auto integer = [&](const char *key, int fallback) {
        const auto v = command.string(key);
        if (!v) return fallback;
        try { return std::stoi(*v); } catch (...) { return fallback; }
    };
    remotes::Seen seen;
    seen.id = id;
    seen.suggested = text("name").substr(0, 20);
    seen.board = text("board").substr(0, 24);
    seen.firmware = text("firmware").substr(0, 12);
    seen.inputs = text("inputs").substr(0, 80);
    seen.grove = text("grove").substr(0, 16);
    seen.ip = text("ip").substr(0, 40);
    seen.rssi = integer("rssi", 0);
    seen.batteryMv = integer("battery_mv", 0);
    seen.batteryPercent = integer("battery_percent", -1);
    seen.minutesLeft = integer("minutes_left", -1);
    seen.usb = parseUiSettingsBool(text("usb"), false);
    seen.charging = parseUiSettingsBool(text("charging"), false);
    seen.stayAwake = parseUiSettingsBool(text("stay_awake"), false);
    seen.at = std::chrono::steady_clock::now();

    const hwconf::Document doc = hwconf::parse(hardware::configStore().info().text);
    const auto names = remotes::namesById(doc);
    const auto named = names.find(id);
    const bool used = remotes::sectionEnabled(doc) && named != names.end();
    const remotes::Setup setup = remotes::setupFor(doc, used ? named->second : seen.suggested);

    std::string action;
    {
        std::lock_guard<std::mutex> lock(remotesMutex_);
        const bool fresh = remotesSeen_.find(id) == remotesSeen_.end();
        remotesSeen_[id] = seen;
        if (fresh)
            std::cerr << "M5Stick remote " << id << " (" << seen.suggested << ") at " << seen.ip << (used ? ", in use as " + named->second : ", not named") << '\n';
        if (used) {
            const auto queued = remoteActions_.find(remotes::keyPrefix(named->second));
            if (queued != remoteActions_.end()) {
                action = queued->second;
                // Every stick of the name gets it: drop it once one has taken it and a second has passed.
                remoteActions_.erase(queued);
            }
        }
    }
    const bool standby = camera_.state() == CameraState::Standby;
    std::ostringstream body;
    body << "\"name\":\"" << escapeJson(used ? named->second : seen.suggested) << "\""
         << ",\"used\":" << (used ? "true" : "false")
         << ",\"tally\":" << (setup.tally ? "true" : "false")
         << ",\"drop_blink\":" << (setup.dropBlink ? "true" : "false")
         << ",\"stay_awake\":" << (setup.stayAwake ? "true" : "false")
         << ",\"screen_rotation\":" << setup.screenRotation
         << ",\"screen_background\":\"" << setup.screenBackground << "\""
         << ",\"grove\":\"" << escapeJson(setup.grove) << "\""
         << ",\"recording\":" << (camera_.isRecording() ? "true" : "false")
         << ",\"standby\":" << (standby ? "true" : "false")
         << ",\"focus_peaking_enabled\":" << (readSharedUiSettings().focusPeakingEnabled ? "true" : "false");
    if (!action.empty())
        body << ",\"local\":\"" << escapeJson(action) << "\"";
    return okReply(command.id, body.str());
}

namespace {
// The characters a control's widest value takes (FOCUS 0.23-0.26m, ISO 51200, SHUTTER 1/8000, FPS 23.98), so the stick draws
// every value of it at one size while a knob turns. 0 for a control without a fixed form (LUT names).
std::size_t remoteValueWidth(const RemoteFeedback &feedback)
{
    const std::string &label = feedback.label, &value = feedback.value;
    static const std::map<std::string, std::size_t> widest = {
        {"ISO", 5}, {"FPS", 5}, {"WB", 6}, {"EV", 6}, {"RES", 9}, {"IRIS", 4}, {"WIPE", 4}, {"OPACITY", 4},
        {"PEAKING", 4}, {"ZEBRA", 4}, {"INPUT", 4}, {"PHONES", 4}, {"CONTROLS", 4}};
    std::size_t width = feedback.width;   // FOCUS: from the lens and the setting (0.23-0.26m, 0.25m, 42%)
    if (width == 0 && label == "SHUTTER")
        width = value.find('/') != std::string::npos ? 6 : 5;    // 1/8000 or an angle (172.8)
    else if (width == 0)
        if (const auto it = widest.find(label); it != widest.end()) width = it->second;
    return std::max(width, value.size());
}

// ,"label":"ISO","value":"800","value_width":5 for a remote_input reply, or nothing.
std::string remoteFeedbackJson(const RemoteFeedback &feedback)
{
    if (feedback.label.empty()) return {};
    return ",\"label\":\"" + escapeJson(feedback.label) + "\",\"value\":\"" + escapeJson(feedback.value) + "\",\"value_width\":" +
           std::to_string(remoteValueWidth(feedback));
}
} // namespace

// remote_input: id= (a stick) or name= (the WebUI's Test), input=a|b|g32|g33|enc0..3|pot0..1, then gesture=press|single|
// double|triple|hold|cw|ccw (steps= for turns) or value=0..4095 (pots). Runs what the file holds for that input, through
// the same path as the GPIO and NeoRotary inputs. remote_battery is the stick's own: the reply says local=battery.
std::string ApertarCoreApp::remoteInputReply(const ControlCommand &command)
{
    const hwconf::Document doc = hwconf::parse(hardware::configStore().info().text);
    if (!remotes::sectionEnabled(doc))
        return errorReply(command.id, "M5 remote is switched off: switch it on and save first.");
    std::string name = command.string("name").value_or("");
    if (const auto id = command.string("id")) {
        const auto names = remotes::namesById(doc);
        const auto it = names.find(*id);
        if (it == names.end())
            return errorReply(command.id, "Name this remote in the WebUI first.");
        name = it->second;
    }
    if (name.empty())
        return errorReply(command.id, "remote_input needs id= or name=.");
    const std::string input = command.string("input").value_or("");
    if (!remotes::knownInput(input))
        return errorReply(command.id, "Unknown input " + input + ".");
    const std::string prefix = remotes::keyPrefix(name);
    const remotes::Setup setup = remotes::setupFor(doc, name);

    // A pot: the value through the Grove analog mapping ([grove_analog] a0 keys: target, _min, _max, _step, _mode).
    if (remotes::potInput(input)) {
        const auto raw = command.number("value");
        if (!raw || !std::isfinite(*raw))
            return errorReply(command.id, "A pot sends value=0..4095.");
        const auto target = remotes::value(doc, name, input);
        if (!target || *target == "none")
            return okReply(command.id, "\"action\":\"none\"");
        GroveAnalogInput::AnalogEvent event;
        event.target = hardware::actions::canonicalAnalogTarget(*target);
        if (event.target.empty())
            return okReply(command.id, "\"action\":\"none\"");
        event.raw = static_cast<int>(std::clamp(*raw, 0.0, 4095.0));
        event.normalized = event.raw / 4095.0;
        auto number = [&](const char *suffix) {
            const auto v = remotes::value(doc, name, input + suffix);
            if (!v) return std::numeric_limits<double>::quiet_NaN();
            try { return std::stod(*v); } catch (...) { return std::numeric_limits<double>::quiet_NaN(); }
        };
        event.minValue = number("_min");
        event.maxValue = number("_max");
        event.step = number("_step");
        event.usePresets = remotes::value(doc, name, input + "_mode").value_or("") == "preset";
        noteInputSeen("m5_remote|" + prefix + "_" + input);
        handleHardwareAnalogInput(event);
        return okReply(command.id, "\"action\":\"" + escapeJson(event.target) + "\"" + remoteFeedbackJson(remoteFeedback(event.target)));
    }

    const std::string gesture = command.string("gesture").value_or("");
    const auto suffix = remotes::gestureSuffix(gesture);
    if (!suffix)
        return errorReply(command.id, "gesture must be press, single, double, triple, hold, cw or ccw.");
    const bool turn = gesture == "cw" || gesture == "ccw";
    if (turn && !remotes::encoderInput(input))
        return errorReply(command.id, input + " has no turns.");

    // A NeoRotary 4 on the stick that works like the camera's: its keys in [neorotary4] (encoderN_press for Press).
    std::string section = std::string(remotes::kSection);
    std::string key = prefix + "_" + input + *suffix;
    const bool neo = remotes::encoderInput(input) && (setup.grove == "auto" || setup.grove == "neorotary4");
    if (neo && setup.neorotary4 == "camera") {
        section = "neorotary4";
        key = "encoder" + input.substr(3) + (suffix->empty() ? std::string("_press") : *suffix);
    }
    // With an action on Press, a single click is not used: the press already ran it (every button and knob press).
    if (gesture == "single") {
        const std::string pressKey = neo && setup.neorotary4 == "camera" ? "encoder" + input.substr(3) + "_press" : prefix + "_" + input;
        const auto press = hwconf::valueOf(doc, section, pressKey);
        if (press && !press->empty() && *press != "none")
            return okReply(command.id, "\"action\":\"none\"");
    }
    const auto assigned = hwconf::valueOf(doc, section, key);
    noteInputSeen(section + "|" + key);
    if (!assigned || assigned->empty() || *assigned == "none") {
        // A click sends press and then single: when another gesture of this input has an action, the unused one
        // passes quietly, so the stick keeps the first reply (RECORDING) on its screen. NOT SET only for an input
        // with nothing on it.
        const std::string base = neo && setup.neorotary4 == "camera" ? "encoder" + input.substr(3) : prefix + "_" + input;
        bool anySet = false;
        for (const char *other : {"", "_press", "_single", "_double", "_triple", "_hold", "_cw", "_ccw"}) {
            const auto v = hwconf::valueOf(doc, section, base + other);
            anySet = anySet || (v && !v->empty() && *v != "none");
        }
        return okReply(command.id, anySet ? std::string("\"action\":\"none\"") : std::string("\"action\":\"none\",\"text\":\"NOT SET\""));
    }

    // remote_battery: the stick shows its battery screen; the rest of a list still runs on the camera.
    std::string actions;
    bool battery = false;
    {
        std::stringstream list(*assigned);
        std::string item;
        while (std::getline(list, item, ',')) {
            const std::string token = hardware::actions::normalizeToken(item);
            if (token == "remote_battery")
                battery = true;
            else if (!token.empty())
                actions += (actions.empty() ? "" : ",") + item;
        }
    }
    if (!actions.empty()) {
        int times = 1;
        if (turn) {
            const auto steps = command.number("steps");
            times = steps && std::isfinite(*steps) ? std::clamp(static_cast<int>(*steps), 1, 20) : 1;
        }
        for (int i = 0; i < times; ++i)
            handleHardwareInputAction(actions, !turn);   // a turn does not wake from standby, as on the knob
    }
    std::string body = "\"action\":\"" + escapeJson(*assigned) + "\",\"section\":\"" + escapeJson(section) + "\",\"key\":\"" +
                       escapeJson(key) + "\"";
    if (battery)
        body += ",\"local\":\"battery\"";
    body += remoteFeedbackJson(remoteFeedback(actions));
    return okReply(command.id, body);
}

// For the stick's screen while a knob turns: a short label and the value after the action, read back from the
// settings (ISO 800, WB 5600K, SHUTTER 180, FOCUS 42%), and for FOCUS its widest form. The first action of a list that
// has a value counts.
RemoteFeedback ApertarCoreApp::remoteFeedback(const std::string &actionOrTarget)
{
    const auto starts = [](const std::string &token, std::initializer_list<const char *> prefixes) {
        for (const char *p : prefixes)
            if (token.rfind(p, 0) == 0) return true;
        return false;
    };
    const auto percent = [](double fraction) { return std::to_string(static_cast<int>(std::lround(fraction * 100.0))) + "%"; };
    std::stringstream list(actionOrTarget);
    std::string item;
    while (std::getline(list, item, ',')) {
        const std::string token = hardware::actions::normalizeToken(item);
        if (token.empty()) continue;
        const SharedUiSettingsSnapshot ui = readSharedUiSettings();
        const CaptureSettings s = camera_.settings();
        if (starts(token, {"iso"}))
            return {"ISO", s.isoAuto ? "AUTO" : std::to_string(s.iso)};
        if (starts(token, {"shutter"})) {
            if (s.shutterAuto) return {"SHUTTER", "AUTO"};
            if (ui.photoModeEnabled || camera_.timelapseActive())
                return {"SHUTTER", "1/" + std::to_string(static_cast<long>(std::lround(1000000.0 / std::max<uint32_t>(1, s.shutterUs))))};
            return {"SHUTTER", compactNumber(std::round(s.shutterUs * s.fps * 360.0 / 1000000.0 * 10.0) / 10.0)};
        }
        if (starts(token, {"fps"})) {
            // At most four digits and a dot (23.976 -> 23.98, 119.88 -> 119.9), so FPS keeps one size on the stick.
            const double scale = s.fps >= 1000.0 ? 1.0 : s.fps >= 100.0 ? 10.0 : s.fps >= 10.0 ? 100.0 : 1000.0;
            return {"FPS", compactNumber(std::round(s.fps * scale) / scale)};
        }
        if (starts(token, {"wb", "white_balance", "whitebalance"}))
            return {"WB", s.whiteBalanceAuto ? "AUTO" : std::to_string(s.whiteBalanceKelvin) + "K"};
        if (starts(token, {"ev_"})) {
            const int thirds = static_cast<int>(std::lround(s.exposureCompensation * 3.0));
            const int whole = std::abs(thirds) / 3, rest = std::abs(thirds) % 3;
            std::string text = thirds > 0 ? "+" : (thirds < 0 ? "-" : "");
            text += whole || !rest ? std::to_string(whole) : "";
            if (rest) text += std::string(whole ? " " : "") + std::to_string(rest) + "/3";
            return {"EV", text};
        }
        if (starts(token, {"resolution", "res_"}) || token == "res")
            return {"RES", std::to_string(s.resolution.width) + "x" + std::to_string(s.resolution.height)};
        if (starts(token, {"lens_focus", "focus_far", "focus_near", "focus_position"})) {
            // The focus distance as the lens reports it, in metres (its zone: 2.2-6.5m, INF at the far end), as the
            // lens panel shows it; a lens without distances: the position in % of its range.
            const hardware::cef168::Status status = lens_.read(false);
            const auto metres = [](double m) {
                char text[16];
                std::snprintf(text, sizeof(text), m < 1.0 ? "%.2f" : (m < 10.0 ? "%.1f" : "%.0f"), m);
                return std::string(text);
            };
            double nearM = 0.0, farM = 0.0;
            bool infinite = false;
            if (status.data && status.data->distanceMinCm != 0) {
                const unsigned nearCm = status.data->distanceMinCm, farCm = status.data->distanceMaxCm;
                infinite = farCm == hardware::cef168::kInfiniteCm || nearCm == hardware::cef168::kInfiniteCm;
                nearM = nearCm == hardware::cef168::kInfiniteCm ? 0.0 : nearCm / 100.0;
                farM = infinite ? 0.0 : farCm / 100.0;
            } else if (status.serial.connected && status.serial.distance && status.serial.distance->minMetres > 0.0) {
                nearM = status.serial.distance->minMetres;
                infinite = status.serial.distance->infinite;
                farM = infinite ? 0.0 : status.serial.distance->maxMetres;
            }
            // [lens] ui_focus_distance_mean: one value, the middle of the zone (INF for a zone that reaches it), as the
            // camera screen, the HDMI and the WebUI show it.
            const bool mean = status.settings.uiFocusDistanceMean;
            const std::size_t width = mean ? 5 : 10;   // 0.25m, or 0.23-0.26m
            if (infinite && (nearM <= 0.0 || mean)) return {"FOCUS", "INF", width};
            if (nearM > 0.0) {
                const std::string low = metres(nearM);
                if (infinite) return {"FOCUS", low + "m-INF", width};
                if (mean) return {"FOCUS", metres(farM > 0.0 ? std::round((nearM + farM) * 50.0) / 100.0 : nearM) + "m", width};
                const std::string high = farM > 0.0 ? metres(farM) : low;
                return {"FOCUS", low == high ? low + "m" : low + "-" + high + "m", width};
            }
            const auto range = hardware::cef168::statusFocusRange(status);
            if (!status.data || !range || range->second <= range->first) return {"FOCUS", ""};
            return {"FOCUS", percent((status.data->focusCurrent - range->first) / static_cast<double>(range->second - range->first)), 4};
        }
        if (starts(token, {"lens_iris", "iris"})) {
            const auto iris = lens_.iris();
            return {"IRIS", iris ? "F" + compactNumber(std::round(*iris * 10.0) / 10.0) : ""};
        }
        if (token == "preview_wipe_direction") continue;
        if (starts(token, {"preview_wipe", "wipe"}))
            return {"WIPE", std::to_string(ui.previewWipe) + "%"};
        if (starts(token, {"preview_opacity", "opacity_preview", "stack_opacity"}) || token == "opacity_up" || token == "opacity_down")
            return {"OPACITY", std::to_string(ui.previewOpacity) + "%"};
        if (starts(token, {"lut"})) {
            std::string file = ui.lutPreviewFile;
            if (const auto dot = file.rfind('.'); dot != std::string::npos) file.resize(dot);
            return {"LUT", ui.lutPreviewEnabled ? file.substr(0, 19) : "OFF"};
        }
        if (token == "focus_peaking_threshold") return {"PEAKING", percent(ui.focusPeakingThreshold)};
        if (token == "zebra_threshold") return {"ZEBRA", percent(ui.zebraThreshold)};
        if (token == "input_volume") return {"INPUT", std::to_string(ui.inputVolume) + "%"};
        if (token == "headphone_volume") return {"PHONES", std::to_string(ui.headphoneVolume) + "%"};
        if (token == "camera_controls_opacity") return {"CONTROLS", percent(ui.cameraControlsOpacity)};
    }
    return {"", ""};
}

// list_remotes (and get_state's remotes): every stick heard from or named in the file, with its battery.
std::string ApertarCoreApp::remotesJson() const
{
    const hwconf::Document doc = hwconf::parse(hardware::configStore().info().text);
    const auto names = remotes::namesById(doc);
    const bool enabled = remotes::sectionEnabled(doc);
    std::map<std::string, remotes::Seen> seen;
    {
        std::lock_guard<std::mutex> lock(remotesMutex_);
        seen = remotesSeen_;
    }
    const auto now = std::chrono::steady_clock::now();
    std::ostringstream out;
    out << "[";
    bool first = true;
    auto one = [&](const std::string &id, const remotes::Seen *s) {
        const auto named = names.find(id);
        const bool used = enabled && named != names.end();
        const remotes::Setup setup = remotes::setupFor(doc, used ? named->second : (s ? s->suggested : std::string()));
        out << (first ? "" : ",") << "{\"id\":\"" << id << "\""
            << ",\"name\":\"" << escapeJson(named != names.end() ? named->second : std::string()) << "\""
            << ",\"suggested\":\"" << escapeJson(s ? s->suggested : std::string()) << "\""
            << ",\"used\":" << (used ? "true" : "false");
        first = false;
        if (s) {
            const long long ago = std::chrono::duration_cast<std::chrono::seconds>(now - s->at).count();
            // A stick reports every minute: three missed reports and it counts as gone.
            out << ",\"connected\":" << (ago <= 200 ? "true" : "false") << ",\"last_seen_s\":" << ago
                << ",\"ip\":\"" << escapeJson(s->ip) << "\",\"board\":\"" << escapeJson(s->board) << "\""
                << ",\"firmware\":\"" << escapeJson(s->firmware) << "\",\"inputs\":\"" << escapeJson(s->inputs) << "\""
                << ",\"grove_found\":\"" << escapeJson(s->grove) << "\",\"rssi\":" << s->rssi
                << ",\"battery_mv\":" << s->batteryMv << ",\"battery_percent\":" << s->batteryPercent
                << ",\"minutes_left\":" << s->minutesLeft << ",\"usb\":" << (s->usb ? "true" : "false")
                << ",\"charging\":" << (s->charging ? "true" : "false");
        } else {
            out << ",\"connected\":false,\"last_seen_s\":null";
        }
        out << ",\"tally\":" << (setup.tally ? "true" : "false") << ",\"drop_blink\":" << (setup.dropBlink ? "true" : "false") << ",\"stay_awake\":" << (setup.stayAwake ? "true" : "false")
            << ",\"hdmi_battery\":\"" << setup.hdmiBattery << "\""
            << ",\"screen_rotation\":" << setup.screenRotation
            << ",\"screen_background\":\"" << setup.screenBackground << "\""
            << ",\"grove\":\"" << escapeJson(setup.grove) << "\",\"neorotary4\":\"" << escapeJson(setup.neorotary4) << "\"}";
    };
    for (const auto &[id, s] : seen)
        one(id, &s);
    for (const auto &[id, name] : names)
        if (seen.find(id) == seen.end())
            one(id, nullptr);
    out << "]";
    return out.str();
}

// set_remote: id= name= names a stick (name=none: not in use); name= with any of tally, drop_blink, stay_awake
// (true|false), screen_rotation (0|90|180|270), screen_background (black|white), hdmi_battery (off|percent|time)
// (true|false), grove (auto|none|buttons|pot|pots|encoder|neorotary4), neorotary4 (camera|own) sets that name's switches;
// name= field=<input><suffix> value=<actions> assigns an input (a_single=record_toggle; value=none or empty removes it);
// name= action=identify|battery: queued for the stick's next hello. Through the store like set_buffer_mode.
std::string ApertarCoreApp::setRemoteReply(const ControlCommand &command)
{
    std::vector<hwconf::Edit> edits;
    const std::string name = command.string("name").value_or("");
    if (const auto id = command.string("id")) {
        if (!remotes::validId(*id))
            return errorReply(command.id, "id is the stick's 12 hex digits.");
        if (name.empty() || name == "none")
            edits.push_back({hwconf::Edit::Op::Unset, "m5_remote", "stick_" + *id, ""});
        else if (!remotes::validName(name))
            return errorReply(command.id, "A name is 1 to 20 of a-z, 0-9 and -.");
        else
            edits.push_back({hwconf::Edit::Op::Set, "m5_remote", "stick_" + *id, name});
    } else {
        if (!remotes::validName(name))
            return errorReply(command.id, "set_remote needs name= (and id= to name a stick).");
        if (const auto action = command.string("action")) {
            if (*action != "identify" && *action != "battery")
                return errorReply(command.id, "action is identify or battery.");
            std::lock_guard<std::mutex> lock(remotesMutex_);
            remoteActions_[remotes::keyPrefix(name)] = *action;
            return okReply(command.id, "\"queued\":\"" + escapeJson(*action) + "\"");
        }
        const std::string prefix = remotes::keyPrefix(name);
        if (const auto h = command.string("hdmi_battery")) {
            const auto parsed = boolFieldValue(*h);
            if (*h != "off" && *h != "percent" && *h != "time" && !parsed)
                return errorReply(command.id, "hdmi_battery is off, percent or time.");
            const std::string mode = (*h == "percent" || *h == "time") ? *h : (*h == "off" || !*parsed) ? "off" : "percent";
            edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_hdmi_battery", mode});
        }
        if (const auto r = command.string("screen_rotation")) {
            if (*r != "0" && *r != "90" && *r != "180" && *r != "270")
                return errorReply(command.id, "screen_rotation is 0, 90, 180 or 270.");
            edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_screen_rotation", *r});
        }
        if (const auto b = command.string("screen_background")) {
            if (*b != "black" && *b != "white")
                return errorReply(command.id, "screen_background is black or white.");
            edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_screen_background", *b});
        }
        for (const char *flag : {"tally", "drop_blink", "stay_awake"}) {
            if (const auto v = command.string(flag)) {
                const auto parsed = boolFieldValue(*v);
                if (!parsed)
                    return errorReply(command.id, std::string(flag) + " must be true or false.");
                edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_" + flag, *parsed ? "true" : "false"});
            }
        }
        if (const auto g = command.string("grove")) {
            if (!remotes::inList(*g, remotes::kGroveModes))
                return errorReply(command.id, "grove is auto, none, buttons, pot, pots, encoder or neorotary4.");
            edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_grove", *g});
        }
        if (const auto n = command.string("neorotary4")) {
            if (*n != "camera" && *n != "own")
                return errorReply(command.id, "neorotary4 is camera or own.");
            edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_neorotary4", *n});
        }
        if (const auto field = command.string("field")) {
            if (!remotes::knownField(*field) || remotes::inList(*field, remotes::kSettings))
                return errorReply(command.id, "Unknown input field " + *field + ".");
            const std::string value = trimAscii(command.string("value").value_or(""));
            if (value.find_first_of("#;\n\r=") != std::string::npos)
                return errorReply(command.id, "A value cannot hold # ; = or a line break.");
            if (value.empty() || value == "none")
                edits.push_back({hwconf::Edit::Op::Unset, "m5_remote", prefix + "_" + *field, ""});
            else
                edits.push_back({hwconf::Edit::Op::Set, "m5_remote", prefix + "_" + *field, value});
        }
    }
    if (edits.empty())
        return errorReply(command.id, "set_remote: nothing to change.");
    hardware::HardwareConfigStore &store = hardware::configStore();
    const std::string base = command.string("base").value_or("");
    hardware::StoreFlags flags;
    flags.backup = true;
    const hardware::StoreResult result = store.edit(base.empty() ? store.currentRevision() : base, edits,
                                                    command.string("by").value_or("api"), flags, hardwareConfigFacts());
    if (!result.ok)
        return errorReply(command.id, result.error);
    return okReply(command.id, "\"revision\":\"" + escapeJson(result.revision) + "\",\"written\":" +
                                   (result.written ? "true" : "false") + ",\"remotes\":" + remotesJson());
}

// set_hotspot ssid= password=: the camera's own Wi-Fi network, in UI.conf (hotspotSsid, hotspotPassword: the keys the
// touch UI's Wi-Fi page writes and the network helper reads every 10 s). When the hotspot runs it restarts under the
// new name 2 s after this reply, so the page that asked gets its answer first; devices then join the new network.
std::string ApertarCoreApp::setHotspotReply(const ControlCommand &command)
{
    const std::string ssid = trimAscii(command.string("ssid").value_or(""));
    const auto password = command.string("password");
    if (ssid.empty() || ssid.size() > 32)
        return errorReply(command.id, "A hotspot name is 1 to 32 characters.");
    for (const char c : ssid)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == ' '))
            return errorReply(command.id, "A hotspot name uses letters, digits, space, - _ and .");
    std::vector<std::pair<std::string, std::string>> updates{{"hotspotSsid", ssid}};
    if (password && !password->empty()) {
        if (password->size() < 8 || password->size() > 63)
            return errorReply(command.id, "A hotspot password is 8 to 63 characters.");
        for (const char c : *password)
            if (c < 0x21 || c > 0x7e || c == '\'' || c == '"' || c == '\\')
                return errorReply(command.id, "A hotspot password uses letters, digits and symbols other than quotes and \\.");
        updates.emplace_back("hotspotPassword", *password);
    }
    if (!updateSharedUiGeneralSettings(updates))
        return errorReply(command.id, "Could not save the hotspot settings.");
    const auto active = runShellCommandCapture("/usr/bin/timeout 5s nmcli -t -f NAME connection show --active 2>/dev/null");
    const bool running = active.output.find("Apertar Hotspot") != std::string::npos;
    if (running) {
        const std::string pass = password && !password->empty() ? *password : readSharedUiSettings().hotspotPassword;
        std::thread([ssid, pass]() {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            runShellCommandCapture("/usr/bin/timeout 10s nmcli connection delete 'Apertar Hotspot' >/dev/null 2>&1");
            runShellCommandCapture("/usr/bin/timeout 25s nmcli --wait 20 device wifi hotspot con-name 'Apertar Hotspot' ssid " +
                                   shellQuote(ssid) + " password " + shellQuote(pass) + " >/dev/null 2>&1");
        }).detach();
    }
    return okReply(command.id, "\"hotspot_ssid\":\"" + escapeJson(ssid) + "\",\"restarting\":" + (running ? "true" : "false"));
}

std::string ApertarCoreApp::buildHardwareConfigFileJson()
{
    const std::filesystem::path path = editableHardwareConfigPath();
    const hardware::StoreInfo info = hardware::configStore().info();
    std::error_code ec;
    const bool exists = info.exists;
    // The model, the peripherals and the issues are of the file Core runs; text is what the editor starts from.
    const hwconf::Document doc = hwconf::parse(info.text);
    const hwconf::Facts facts = hardwareConfigFacts();
    const std::vector<hwconf::Issue> issues = hwconf::validate(info.text, facts);
    const size_t errors = controlsErrorCount(issues);

    // A missing file starts from a /boot copy when there is one (the readers take its sections), else the template.
    std::string text = info.text;
    std::string bootCopy;
    if (!exists) {
        for (const char *candidate : { "/boot/firmware/apertar-hardware.conf", "/boot/apertar-hardware.conf" }) {
            if (std::filesystem::is_regular_file(candidate, ec)) {
                bootCopy = candidate;
                text = readTextFileRaw(candidate);
                break;
            }
            ec.clear();
        }
        if (bootCopy.empty())
            text = defaultHardwareConfigTemplate();
    }
    uint64_t sizeBytes = static_cast<uint64_t>(text.size());
    if (exists) {
        const auto fileSize = std::filesystem::file_size(path, ec);
        if (!ec)
            sizeBytes = static_cast<uint64_t>(fileSize);
    }
    ec.clear();

    std::string modifiedText = exists ? formatFileTimestampHuman(std::filesystem::last_write_time(path, ec)) : "Not saved yet";
    if (ec)
        modifiedText = "Unknown";

    std::ostringstream out;
    out << "{\"ok\":true"
        << ",\"path\":\"" << escapeJson(path.string()) << "\""
        << ",\"display_path\":\"" << escapeJson(hardwareConfigDisplayPath(path)) << "\""
        << ",\"exists\":" << (exists ? "true" : "false")
        << ",\"revision\":\"" << escapeJson(info.revision) << "\""
        << ",\"boot_copy\":\"" << escapeJson(bootCopy) << "\""
        << ",\"size_bytes\":" << sizeBytes
        << ",\"size_text\":\"" << escapeJson(formatBytesHuman(sizeBytes)) << "\""
        << ",\"modified_text\":\"" << escapeJson(modifiedText) << "\""
        << ",\"text\":\"" << escapeJson(text) << "\""
        << ",\"written_by\":\"" << escapeJson(info.writtenBy) << "\""
        << ",\"written_at\":\"" << escapeJson(info.writtenAt) << "\""
        << ",\"errors\":" << errors
        << ",\"warnings\":" << issues.size() - errors
        << ",\"issues\":" << controlsIssuesJson(issues)
        << ",\"replaced\":" << controlsReplacedJson(hardware::configStore().replacedByDefault())
        << ",\"model\":" << hwconf::modelJson(doc)
        << ",\"peripherals\":[" << gpioPeripheralJson(doc)
        << "," << i2cPeripheralJson(doc, "neorotary4", "NeoRotary 4", 0x49, neoRotary4Input_.enabled(), neoRotary4Input_.lastError())
        << "," << i2cPeripheralJson(doc, "pcf8574", "PCF8574 buttons", 0x20, pcf8574Input_.enabled(), pcf8574Input_.lastError())
        << "," << i2cPeripheralJson(doc, "grove_analog", "Grove analog (ADC)", 0x04, groveAnalogInput_.enabled(), groveAnalogInput_.lastError())
        << "," << cfeHatPeripheralJson(doc, options_.mediaRoot)
        << "," << outputPeripheralJson(doc, "recording_indicator", "Tally LED",
                                       recordingIndicatorOutput_.enabled(), recordingIndicatorOutput_.lastError())
        << "," << outputPeripheralJson(doc, "trigger_output", "Trigger output",
                                       triggerOutput_.enabled(), triggerOutput_.lastError())
        << "],\"i2c_buses\":" << i2cBusesJson()
        << ",\"apply\":" << controlsApplyJson()
        << ",\"dpi_lines\":[";
    for (size_t i = 0; i < facts.dpiLines.size(); ++i)
        out << (i ? "," : "") << facts.dpiLines[i];
    // The GPIO chips a chip= setting can name; "header" marks the one chip=auto means.
    out << "],\"gpio_chips\":[";
    for (size_t i = 0; i < facts.gpioChips.size(); ++i) {
        const hwconf::GpioChipFact &chip = facts.gpioChips[i];
        out << (i ? "," : "") << "{\"path\":\"" << escapeJson(chip.path) << "\",\"label\":\"" << escapeJson(chip.label)
            << "\",\"lines\":" << chip.lines << ",\"header\":" << (chip.path == facts.headerChip ? "true" : "false") << "}";
    }
    out << "]}";
    return out.str();
}

std::string ApertarCoreApp::handleCommand(const ControlCommand &command)
{
    // The secondary takes the allowlist's commands only (design 4.2); the rest is the primary's.
    if (secondaryRole() && !commandclasses::allowedOnSecondary(command.name))
        return errorReply(command.id, commandclasses::kSecondaryRefusal);
    // The WebUI's Try and Remote controls: the actions are commands that take the command lock themselves.
    if (command.name == "test_input")
        return testInputReply(command);
    // M5Stick remotes and the hotspot: their own locks (the hardware store, remotesMutex_, UI.conf's), not commandMutex_.
    if (command.name == "remote_hello")
        return remoteHelloReply(command);
    if (command.name == "remote_input")
        return remoteInputReply(command);
    if (command.name == "list_remotes")
        return okReply(command.id, "\"remotes\":" + remotesJson());
    if (command.name == "set_remote")
        return setRemoteReply(command);
    if (command.name == "set_hotspot")
        return setHotspotReply(command);
    // Record pressed while the safety-stop thread drains the previous take (it holds commandMutex_ and the controller
    // mutex for that): cut the flush short BEFORE waiting for the lock. The queue's own mutex is all this needs, so the
    // drain ends as soon as the writers have finished the frames they already hold, and the lock below frees up.
    abortSafetyStopFlushForRecord(command.name);
    std::lock_guard<std::mutex> commandLock(commandMutex_);
    // The relay's hook (design 4.1). With no cam1 (not configured, or the Dual sensor switch off) the only work added to
    // today's path is one map lookup for a `camera` field. With cam1 configured: the camera field and the busy window
    // are checked first, then handleCommandLocal runs, and a "both" command that got an ok reply is queued for cam1
    // before the lock goes, so a REC press that waited on the lock sees cam1 busy.
    if (secondaryRole())
        return handleCommandLocal(command);   // the secondary never relays and ignores the camera field (design 4.2)
    const bool cam1Configured = cam1Client_.configured();
    // The ties (amendment A2) matter only to a command with a `camera` field or one that is forwarded.
    commandclasses::Ties ties;
    if (cam1Configured && (command.fields.count("camera") || commandclasses::classOf(command.name) == commandclasses::Class::Both))
        ties = commandclasses::effectiveTies(commandclasses::parseTies(readSharedUiSettings().cam1Settings), camera_.sensorName(),
                                             cam1Client_.snapshot().sensor);
    const auto cameraField = command.fields.find("camera");
    if (cameraField != command.fields.end()) {
        if (const auto refusal = commandclasses::cameraFieldRefusal(command.name, cameraField->second, cam1Configured, ties, command.fields))
            return errorReply(command.id, *refusal);
    }
    if (cam1Configured) {
        if (const auto refusal = cam1RefusalBefore(command))
            return errorReply(command.id, *refusal);
        // `camera=cam1` goes to cam1 alone and never runs locally (design 4.1 The hook).
        if (cameraField != command.fields.end() && cameraField->second == "cam1" && commandclasses::takesCameraField(command.name))
            return handleCam1Only(command, ties);
    }
    const std::string reply = handleCommandLocal(command);
    // Standby is the primary's own flag for the relay thread, which must not ask the controller (its mutex_).
    if (command.name == "enter_standby" && reply.find("\"standby\":true") != std::string::npos)
        primaryStandby_.store(true, std::memory_order_release);
    else if (command.name == "wake" && reply.rfind("{\"ok\":true", 0) == 0)
        primaryStandby_.store(false, std::memory_order_release);
    if (cam1Configured) {
        cam1ForwardAfter(command, reply, ties);
        if (command.name != "ping" && command.name != "get_state")   // the polls change nothing the relay reads
            publishRelayView(command.name);
    }
    return reply;
}

// What the relay refuses before the local command runs: a Dual sensor switch while cam1 records (amendment A1), the
// commands cam1's own take excludes (design 4.3), and the busy window's wait for a record_start (1 s, then "One
// moment."). Part 1 has no take with cam1, so a record_start only ever waits here; the 10 s drop has nothing to drop yet.
std::optional<std::string> ApertarCoreApp::cam1RefusalBefore(const ControlCommand &command)
{
    ControlClient::Snapshot cam1 = cam1Client_.snapshot();
    if (command.name == "set_dual_sensor_enabled" && cam1.recording)
        return std::string("Stop recording first.");
    const bool filterOnly = command.name == "set_mode_ladder" && commandclasses::isAspectsOnlyLadder(command.fields);   // accepted in a take
    if (cam1.recording && !camera_.isRecording() && !filterOnly && commandclasses::refusedWhileCam1Records(command.name))
        return std::string(cam1state::kCam1RecordingRefusal);
    if (command.name == "record_start") {
        cam1state::BusyVerdict verdict = cam1state::busyVerdict(cam1.pending, cam1.busyForMs, false);
        if (verdict == cam1state::BusyVerdict::Wait) {
            cam1Client_.waitForIdle(cam1state::kBusyWaitMs);
            cam1 = cam1Client_.snapshot();
            verdict = cam1state::busyVerdict(cam1.pending, cam1.busyForMs, true);
        }
        if (verdict == cam1state::BusyVerdict::Refuse)
            return std::string(cam1state::kBusyRefusal);
    }
    return std::nullopt;
}

// After the local ok: the one place a command goes to cam1. The seam for part 2's tie filter is
// commandclasses::planForward. A forward that cannot be sent (no link) is dropped; the resync on relink catches up.
void ApertarCoreApp::cam1ForwardAfter(const ControlCommand &command, const std::string &reply, const commandclasses::Ties &ties)
{
    const commandclasses::ForwardPlan plan = commandclasses::planForward(command.name, command.fields, reply, ties);
    if (plan.send)
        cam1Client_.enqueue(command.name, plan.fields);
}

// A `camera=cam1` setter on an untied control (design 4.1 The hook): cam0 does not run it. It is queued for cam1 alone,
// in the same FIFO and busy count as the forwards, and the caller gets ok with no settings body; the result shows in
// cam1.settings at the next poll, and a refusal or a clamp from cam1 in cam1.message. Runs under commandMutex_.
std::string ApertarCoreApp::handleCam1Only(const ControlCommand &command, const commandclasses::Ties &ties)
{
    const ControlClient::Snapshot cam1 = cam1Client_.snapshot();
    if (const auto down = cam1state::linkDownRefusal(cam1WordOf(cam1), cam1.linked))
        return errorReply(command.id, *down);
    if (command.name == "get_mode_ladder" || command.name == "set_mode_ladder") {
        // The relayed ladder pair (design 4.4): cam1's table can only be read from its own reply, so the caller waits for it,
        // up to 1 s. The read is outside the FIFO and the count; the setter goes through both and keeps its order.
        std::map<std::string, std::string> ladderFields = command.fields;
        for (const char *drop : {"id", "cmd", "camera"})
            ladderFields.erase(drop);
        const std::shared_ptr<ControlClient::Reply> reply = command.name == "get_mode_ladder"
            ? cam1Client_.readNow(command.name, ladderFields)
            : cam1Client_.enqueueWithReply(command.name, ladderFields);
        if (!reply)
            return errorReply(command.id, "CAM1 is offline.");
        std::string line;
        if (!reply->wait(cam1state::kBusyWaitMs, &line)) {
            cam1Client_.forget(reply);
            return errorReply(command.id, cam1state::kCam1DidNotAnswer);
        }
        if (!jsonkeys::boolOf(line, "ok").value_or(false))
            return errorReply(command.id, jsonkeys::stringOf(line, "error").value_or("CAM1 refused."));
        return okReply(command.id, resync::replyMembers(line));
    }
    // cam0 records alone: a reconfigure-type setter on cam1 waits for the stop (design 4.3).
    if (commandclasses::reconfiguresCamera(command.name) && (camera_.isRecording() || camera_.rawTakeActive()))
        return errorReply(command.id, cam1state::kCam0RecordingRefusal);
    std::map<std::string, std::string> fields;
    if (command.name == "apply_preset") {
        fields = commandclasses::presetKeysFor(command.fields, ties, commandclasses::PresetReach::Untied);
        if (fields.empty())
            return okReply(command.id);   // nothing in the preset is cam1's to apply
    } else {
        fields = command.fields;
        for (const char *drop : {"id", "cmd", "camera"})
            fields.erase(drop);
    }
    if (!cam1Client_.enqueue(command.name, fields))
        return errorReply(command.id, "CAM1 is offline.");
    return okReply(command.id);
}

namespace {
// The slot clock of the takes (CLOCK_BOOTTIME, the SensorTimestamp domain the controller's gate uses; on the Pi, which
// never suspends, it reads as CLOCK_MONOTONIC) and the wall clock, in microseconds.
int64_t takeClockUs(clockid_t clock)
{
    timespec now{};
    ::clock_gettime(clock, &now);
    return static_cast<int64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
}

takeslots::Rate takeRateOf(double fps)
{
    const auto rate = recordingFrameRate(fps > 0 ? fps : 25.0);
    return takeslots::Rate{rate.first, rate.second};
}

int64_t takePeriodUs(const takeslots::Rate &rate)
{
    return rate.valid() ? 1000000 * rate.den / rate.num : 40000;
}

// cam1's boundary on its own grid (design 6.2, "Two fps in Independent"): (ceil(t / T1) - 1/2) T1. Equal rates keep t.
int64_t onCam1Grid(int64_t boundaryUs, const takeslots::Rate &rate0, const takeslots::Rate &rate1)
{
    if (rate0.num * rate1.den == rate1.num * rate0.den)
        return boundaryUs;
    return takeslots::boundaryUs(takeslots::ceilSlotUs(boundaryUs, rate1), rate1);
}
} // namespace

ApertarCoreApp::Cam1TakeStart ApertarCoreApp::prepareCam1Take(const ControlCommand &command, const TakeViews &views,
                                                              CameraController::TakeOptions &take)
{
    Cam1TakeStart out;
    const ControlClient::Snapshot cam1 = cam1Client_.snapshot();
    takeplan::PressInputs press;
    if (command.fields.count("cameras")) {
        press.explicitCameras = command.string("cameras").value_or("");
        if (!takeplan::maskOfCameras(press.explicitCameras)) {
            out.refused = true;
            out.refusal = takeplan::kCamerasInvalid;
            return out;
        }
    }
    press.recordCameras = views.recordCameras;
    press.previewSource = views.previewSource;
    press.hdmi1Source = views.hdmi1Source;
    press.cam1Word = cam1WordOf(cam1);
    press.busyDropped = cam1.pending > 0 && cam1.busyForMs >= cam1state::kBusyDropMs;
    const takeplan::Decision decision = takeplan::decide(press);
    if (decision.refused) {
        out.refused = true;
        out.refusal = decision.refusal;
        return out;
    }
    out.cameras = decision.cameras;
    if (decision.droppedCam1)
        std::cerr << "ApertarCore take rolls without CAM1 (cam1 " << press.cam1Word << ")\n";

    // One clip number for both names, each built from its own camera's values (design 6.2 step 2). A clip_name given on
    // the command (a hand-made take) stays cam0's.
    const int64_t wallUs = takeClockUs(CLOCK_REALTIME);
    const int64_t bootUs = takeClockUs(CLOCK_BOOTTIME);
    const clipname::TwoNames names = camera_.twoCameraClipNames(cam1names::partnerFrom(cam1.settings, cam1.sensor), wallUs);
    if (!names.ok) {
        out.refused = true;
        out.refusal = names.error;
        return out;
    }
    if (take.clipName.empty() && (out.cameras & takeplan::kCam0))
        take.clipName = names.cam0;
    if (!(out.cameras & takeplan::kCam1))
        return out;   // a cam0-only take starts as today: now, no lead (design 6.2)

    // The slot (design 6.2 step 1) on cam0's grid, the lead from the larger period; cam1's boundary on its own grid.
    const CaptureSettings settings = camera_.settings();
    const takeslots::Rate rate0 = takeRateOf(settings.fps);
    const double fps1 = jsonkeys::numberOf(cam1.settings, "fps").value_or(settings.fps);
    const takeslots::Rate rate1 = takeRateOf(fps1);
    const int64_t lead = takeplan::leadUs(settings.fpsPhaseLock, std::max(takePeriodUs(rate0), takePeriodUs(rate1)));
    if (take.startUs <= 0)
        take.startUs = takeslots::startUsFor(bootUs, lead, rate0);
    if (!take.hasTcOffset) {   // timecode from the slot on both Cores (design 6.3): slot time + the wall clock's offset
        take.hasTcOffset = true;
        take.tcOffsetUs = wallUs - bootUs;
    }
    if (out.cameras == takeplan::kBoth && takeslots::fpsDiffer(fps1, settings.fps))
        take.unsyncedReason = "two frame rates";
    out.cam1StartUs = onCam1Grid(take.startUs, rate0, rate1);

    // Published before the relay can send cam1's record_start (design 4.1 Locks, 6.2 step 3), so a poll answered in between
    // finds cam1's take under rule 1.
    const int64_t pickedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    cam1Client_.publishTake(names.cam1, out.cameras == takeplan::kCam1, out.cam1StartUs, pickedMs);
    out.reply = cam1Client_.sendStart({
        { "cameras", "cam1" },
        { "start_us", std::to_string(out.cam1StartUs) },
        { "clip_name", names.cam1 },
        { "tc_offset_us", std::to_string(take.tcOffsetUs) },
        { "audio_enabled", "false" },
        { "gyro_enabled", "false" },
        { "sound_only", "false" },
    });
    if (!out.reply) {   // the link went between the snapshot and now
        cam1Client_.withdrawTake();
        if (out.cameras == takeplan::kCam1) {
            out.refused = true;
            out.refusal = takeplan::downRefusal("offline");
            return out;
        }
        out.cameras = takeplan::kCam0;
        std::cerr << "ApertarCore take rolls without CAM1 (link down at the start)\n";
    }
    return out;
}

// A cam1-only take (design 6.2): the press waits up to 1 s for cam1's reply. The primary starts no camera and sets no
// takePending_. Runs under commandMutex_; the wait is bounded by kBusyWaitMs.
std::string ApertarCoreApp::startCam1OnlyTake(const ControlCommand &command, const Cam1TakeStart &plan)
{
    std::string line;
    if (!plan.reply->wait(cam1state::kBusyWaitMs, &line)) {
        cam1Client_.abandonTake(plan.cam1StartUs);   // a late start stops at once; the relink rules remember it (rule 2)
        return errorReply(command.id, cam1state::kCam1DidNotAnswer);
    }
    if (!jsonkeys::boolOf(line, "ok").value_or(false)) {
        cam1Client_.withdrawTake();
        return errorReply(command.id, jsonkeys::stringOf(line, "error").value_or("CAM1 refused the take."));
    }
    cam1OnlyTake_.store(true, std::memory_order_release);
    syncRecordingTracking(true);
    publishEvent("{\"event\":\"recording\",\"active\":true}");
    if (cam1Client_.takeClip().empty())   // cam1 left between its reply and here: the relay's end found no take to end
        endCam1OnlyTake();
    return okReply(command.id, "\"recording\":true,\"recording_has_dropped_frames\":false,\"recording_dropped_frames\":0");
}

void ApertarCoreApp::endCam1OnlyTake()
{
    if (!cam1OnlyTake_.exchange(false, std::memory_order_acq_rel))
        return;
    syncRecordingTracking(false);
    publishEvent("{\"event\":\"recording\",\"active\":false}");
    cam1Client_.takeFinished();
}

// Replaces `if (camera_.checkRecordingFailure()) syncRecordingTracking(false);` at the four sites (design 6.2 Failure
// stops). cam0's active:false has gone out already; a two-camera take also stops cam1 on the next slot, with no wait.
void ApertarCoreApp::endFailedTake()
{
    syncRecordingTracking(false);
    if (secondaryRole() || !cam1Client_.configured() || cam1OnlyTakeActive() || cam1Client_.takeClip().empty())
        return;
    const CaptureSettings settings = camera_.settings();
    const takeslots::Rate rate0 = takeRateOf(settings.fps);
    const takeslots::Rate rate1 = takeRateOf(jsonkeys::numberOf(cam1Client_.snapshot().settings, "fps").value_or(settings.fps));
    const int64_t stopUs = onCam1Grid(takeslots::stopUsFor(takeClockUs(CLOCK_BOOTTIME), 0, rate0), rate0, rate1);
    std::cerr << "ApertarCore cam0's take failed: CAM1 stops on the next slot\n";
    cam1Client_.stopTake(stopUs, 0);
    cam1Client_.takeFinished();
}

// The relay's take events (design 4.6): an adopted cam1-only take (tally, `recording` with adopted:true, no pulse), or a
// cam1-only take that ended without a press. On the relay thread with no lock held: publishEvent takes only the event and
// the clients' write locks; nothing here takes commandMutex_ or the controller's mutex_.
void ApertarCoreApp::onCam1TakeChange()
{
    const ControlClient::TakeEvents events = cam1Client_.takeEvents();
    if (events.adopted) {
        cam1OnlyTake_.store(true, std::memory_order_release);
        syncRecordingTracking(true);
        publishEvent("{\"event\":\"recording\",\"active\":true,\"adopted\":true}");
    }
    if (events.ended) {
        if (!events.endReason.empty())
            std::cerr << "ApertarCore cam1-only take ended: " << events.endReason << "\n";
        endCam1OnlyTake();
    }
}

std::string ApertarCoreApp::handleCommandLocal(const ControlCommand &command)
{
    // T47: a command that starts a take, a capture, a media test, standby or an eject opens the yield window
    // first, so a playback decode in flight stops before the take's first frame is written (design §2.7).
    {
        const std::string &name = command.name;
        playback::Hold reason = playback::Hold::None;
        if (name == "record_start" || name == "capture_photo" || name == "timelapse_start") reason = playback::Hold::Recording;
        else if (name == "run_media_speed_test") reason = playback::Hold::MediaTest;
        else if (name == "enter_standby") reason = playback::Hold::Standby;
        else if (name == "eject_media" || name == "format_media") reason = playback::Hold::Media;
        if (reason != playback::Hold::None)
            playbackYield().yieldFor(reason, playbackNowMs());
    }
    if (camera_.checkRecordingFailure()) endFailedTake();
    if (sdBackupRunning_.load()) {
        const std::string &name = command.name;
        if (name == "record_start")
            return errorReply(command.id, "Recording starts after the SD backup finishes, or cancel the backup.");
        if (name == "capture_photo" || (name == "timelapse_start" && !camera_.timelapseActive()))
            return errorReply(command.id, "Photos are taken after the SD backup finishes, or cancel the backup.");
        if (name == "format_media" || name == "eject_media" || name == "mount_media" ||
            name == "run_media_speed_test" || name == "enter_standby")
            return errorReply(command.id, "This is available after the SD backup finishes, or cancel the backup.");
    }
    if (mediaDeleteActive_.load() && (command.name == "capture_photo" || command.name == "record_start" ||
                                      (command.name == "timelapse_start" && !camera_.timelapseActive())))
        return errorReply(command.id, "Deleting media. One moment.");
    if (storagepreroll::prerollActive() &&
        (command.name == "capture_photo" || command.name == "record_start" || command.name == "timelapse_start" ||
         command.name == "format_media" || command.name == "eject_media" || command.name == "mount_media" ||
         command.name == "run_media_speed_test" || command.name == "enter_standby" || command.name == "storage_preroll"))
        return errorReply(command.id, "Storage pre-roll is running. One moment.");
    if ((command.name == "capture_photo" || command.name == "record_start" ||
         (command.name == "timelapse_start" && !camera_.timelapseActive())) && camera_.mediaWritesPending())
        return errorReply(command.id, "Wait for the current capture to finish writing to media.");
    if (command.name == "capture_photo" || command.name == "record_start" ||
        (command.name == "timelapse_start" && !camera_.timelapseActive())) {
        if (const std::string gate = mediaGateError(); !gate.empty())
            return errorReply(command.id, gate);
    }
    const bool mediaAction = command.name == "format_media" || command.name == "eject_media" ||
        command.name == "mount_media" || command.name == "run_media_speed_test";
    bool speedTestActive;
    {
        std::lock_guard lock(mediaSpeedMutex_);
        speedTestActive = mediaSpeedTestRunning_;
    }
    if (mediaAction && (camera_.isRecording() || soundRecordingActive() || cam1RecordingActive() ||
                       camera_.timelapseActive() || camera_.mediaWritesPending() || speedTestActive))
        return errorReply(command.id, "Stop recording, still captures and media tests before changing media.");
    if (speedTestActive && (command.name == "record_start" || command.name == "capture_photo" ||
                            command.name == "timelapse_start" || command.name == "enter_standby"))
        return errorReply(command.id, "Wait for the media speed test to finish first.");
    // A trim never overlaps a take or a media action: wait at most 2 s for a running one, then end it.
    if (command.name == "record_start" || command.name == "capture_photo" ||
        (command.name == "timelapse_start" && !camera_.timelapseActive()) || mediaAction) {
        waitForMediaTrim(command.name, 5000);
        waitForClipMerge(command.name, 5000);
    }
    if (command.name == "user_activity" || command.name == "wake" ||
        command.name.rfind("set_", 0) == 0 || command.name == "capture_photo" ||
        command.name == "record_start" || command.name == "record_stop" ||
        command.name.rfind("timelapse_", 0) == 0) {
        lastUserActivityMs_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    if (command.name == "user_activity")
        return okReply(command.id);
    if (command.name == "set_standby_timeout") {
        const auto seconds = command.number("value");
        if (!seconds || !std::isfinite(*seconds) || *seconds < 0 || *seconds > 86400 ||
            std::floor(*seconds) != *seconds)
            return errorReply(command.id, "Standby timeout must be whole seconds between 0 and 86400.");
        if (!updateSharedUiGeneralSettings({{"standbyTimeoutSeconds", std::to_string(int(*seconds))}}))
            return errorReply(command.id, "Could not save standby timeout.");
        return okReply(command.id, "\"standby_timeout_seconds\":" + std::to_string(int(*seconds)));
    }
    if (command.name == "set_standby_usb_power_off") {
        const auto enabled = command.string("enabled");
        if (!enabled || (*enabled != "true" && *enabled != "false" && *enabled != "1" && *enabled != "0"))
            return errorReply(command.id, "USB standby power requires a boolean enabled value.");
        const bool value = *enabled == "true" || *enabled == "1";
        if (!updateSharedUiGeneralSettings({{"standbyUsbPowerOff", value ? "true" : "false"}}))
            return errorReply(command.id, "Could not save standby USB setting.");
        return okReply(command.id, std::string("\"standby_usb_power_off\":") + (value ? "true" : "false"));
    }
    if (command.name == "enter_standby") {
        if (const auto timeout = command.number("idle_timeout")) {
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (now - lastUserActivityMs_.load() < *timeout * 1000)
                return okReply(command.id);
        }
        if (soundRecordingActive())
            return errorReply(command.id, "Stop recording audio before entering standby.");
        if (!camera_.enterStandby())
            return errorReply(command.id, camera_.lastError());
        stopPreviewPublisher();
        stopMjpegEncoder();
        std::string warning;
        if (!options_.simulateCamera && !secondaryRole() && std::filesystem::exists("/usr/local/libexec/apertar-standby-low-power")) {
            const auto result = standbyLowPower("all");
            if (result.exitCode != 0) {
                warning = "Extra power saving skipped: " + result.output;
                std::cerr << "Apertar standby: " << warning << '\n';
                standbyLowPower("restore");
            }
        }
        if (!options_.simulateCamera && !secondaryRole() && readSharedUiSettings().standbyUsbPowerOff) {
            const auto result = standbyUsbPower("off");
            standbyUsbPoweredOff_.store(result.exitCode == 0);
            if (result.exitCode != 0) {
                if (!warning.empty()) warning += "; ";
                warning += "USB kept powered: " + result.output;
                std::cerr << "Apertar standby: " << warning << '\n';
                standbyUsbPower("on");
            }
        }
        if (!warning.empty())
            return okReply(command.id, "\"standby\":true,\"warning\":\"" + escapeJson(warning) + "\"");
        return okReply(command.id, "\"standby\":true");
    }
    if (command.name == "wake") {
        if (camera_.state() == CameraState::Standby) {
            if (!options_.simulateCamera && !secondaryRole() && std::filesystem::exists("/run/apertar-standby-low-power/settings")) {
                const auto result = standbyLowPower("restore");
                if (result.exitCode != 0)
                    return errorReply(command.id, "Could not restore normal performance: " + result.output);
            }
            if (!options_.simulateCamera && !secondaryRole() &&
                std::filesystem::exists("/run/apertar-standby-usb/ports")) {
                const auto result = standbyUsbPower("on");
                if (result.exitCode != 0)
                    return errorReply(command.id, "Could not restore USB power: " + result.output);
            }
            standbyUsbPoweredOff_.store(false);
            {
                std::lock_guard<std::mutex> lock(previewMutex_);
                previewPublisherRunning_ = true;
            }
            previewThread_ = std::thread(&ApertarCoreApp::runPreviewPublisher, this);
#if APERTARCORE_HAS_JPEG
            {
                std::lock_guard<std::mutex> lock(mjpegMutex_);
                mjpegEncoderRunning_ = true;
            }
            mjpegThread_ = std::thread(&ApertarCoreApp::runMjpegEncoder, this);
#endif
            if (!camera_.wakeFromStandby()) {
                stopPreviewPublisher();
                stopMjpegEncoder();
                return errorReply(command.id, camera_.lastError());
            }
        }
        return okReply(command.id, "\"standby\":false");
    }
    if (camera_.state() == CameraState::Standby &&
        (command.name == "record_start" || command.name == "capture_photo" ||
         command.name == "timelapse_start"))
        return errorReply(command.id, "Wake the camera before capturing.");
    if (command.name == "ping")
        return okReply(command.id, "\"pong\":true");

    if (command.name == "list_sensor_modes") {
        std::ostringstream body;
        body << "\"sensor\":\"" << escapeJson(camera_.sensorName()) << "\",\"modes\":[";
        const auto modes = camera_.sensorModes();
        for (size_t i = 0; i < modes.size(); ++i) {
            const auto &mode = modes[i];
            body << (i > 0 ? "," : "")
                 << "{\"format\":\"" << escapeJson(mode.format) << "\""
                 << ",\"bit_depth\":" << mode.bitDepth
                 << ",\"width\":" << mode.size.width
                 << ",\"height\":" << mode.size.height
                 << ",\"clear_hdr\":" << (mode.clearHdr ? "true" : "false")
                 << ",\"max_fps\":" << jsonNumber(mode.maxFps, 2)
                 << ",\"crop\":\"" << escapeJson(mode.crop) << "\""
                 << ",\"binning\":" << mode.binning
                 << ",\"binning_source\":\"" << escapeJson(mode.binningSource) << "\"}";
        }
        body << "]";
        return okReply(command.id, body.str());
    }

    if (command.name == "controls_last_input") {
        // T42 Listen: the last control that fired, as section and key, and how long ago.
        std::lock_guard<std::mutex> lock(lastInputMutex_);
        const long long ago = lastInputSeq_ == 0 ? -1 : static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - lastInputAt_).count());
        const auto bar = lastInput_.find('|');
        return okReply(command.id, "\"seq\":" + std::to_string(lastInputSeq_) + ",\"section\":\"" +
            escapeJson(bar == std::string::npos ? std::string() : lastInput_.substr(0, bar)) + "\",\"key\":\"" +
            escapeJson(bar == std::string::npos ? lastInput_ : lastInput_.substr(bar + 1)) + "\",\"ms_ago\":" + std::to_string(ago));
    }
    if (command.name == "scan_i2c") {
        // T40: which addresses answer on a bus. One read per address, as the probe does; never an address a Core
        // driver is reading (it is listed as Core's), never during a take.
        if (recordingGateActive())
            return errorReply(command.id, "Not during a take: scan the I2C bus when the camera is idle.");
        const auto busValue = command.number("bus");
        if (!busValue || *busValue < 0 || *busValue > 255)
            return errorReply(command.id, "scan_i2c requires bus.");
        const int bus = static_cast<int>(*busValue);
        const hwconf::Document doc = hwconf::parse(hardware::configStore().currentText());
        std::set<int> held;
        const auto holdIfRunning = [&](const char *section, int fallback, bool running) {
            const auto b = hwconf::integer(hwconf::effectiveValue(doc, section, "bus").value_or("1"));
            const auto a = hwconf::integer(hwconf::effectiveValue(doc, section, "address").value_or(""));
            if (running && b && *b == bus)
                held.insert(a ? static_cast<int>(*a) : fallback);
        };
        holdIfRunning("neorotary4", 0x49, neoRotary4Input_.enabled());
        holdIfRunning("pcf8574", 0x20, pcf8574Input_.enabled());
        holdIfRunning("grove_analog", 0x04, groveAnalogInput_.enabled());
        static const std::map<int, const char *> known = {
            {0x04, "Grove ADC"}, {0x1a, "IMX585 / IMX283 sensor"}, {0x20, "PCF8574"}, {0x21, "PCF8574"}, {0x22, "PCF8574"}, {0x23, "PCF8574"},
            {0x24, "PCF8574"}, {0x25, "PCF8574"}, {0x26, "PCF8574"}, {0x27, "PCF8574"}, {0x34, "CFexpress hat"}, {0x40, "INA219"},
            {0x41, "INA219"}, {0x44, "INA219"}, {0x45, "INA219"}, {0x49, "NeoRotary 4"}, {0x4a, "NeoRotary 4"},
            {0x68, "MPU6050 / BMI gyro"}, {0x69, "MPU6050 / BMI gyro"}};
        std::ostringstream body;
        body << "\"bus\":" << bus << ",\"found\":[";
        bool first = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        for (int address = 0x03; address <= 0x77; ++address) {
            const auto guess = known.find(address);
            std::string by;
            if (held.count(address)) {
                by = "core";
            } else {
                const hardware::I2cProbe probe = hardware::probeI2cAddress(bus, address);
                if (!probe.busExists)
                    return errorReply(command.id, probe.error.empty() ? "No I2C bus " + std::to_string(bus) + "." : probe.error);
                if (std::chrono::steady_clock::now() >= deadline)
                    return errorReply(command.id, "I2C bus " + std::to_string(bus) + " does not answer: check the wiring.");
                if (!probe.found)
                    continue;
                by = probe.kernelDriver ? "kernel" : "";
            }
            body << (first ? "" : ",") << "{\"address\":\"" << hwconf::hex(address) << "\",\"by\":\"" << by << "\",\"guess\":\""
                 << (guess == known.end() ? "" : guess->second) << "\"}";
            first = false;
        }
        body << "]";
        return okReply(command.id, body.str());
    }
    if (command.name == "list_actions")
        return okReply(command.id, hardware::actions::catalogJson());

    if (command.name == "test_output") {
        // T42: one blink of the tally or one trigger pulse, to see which one is wired where.
        const std::string which = command.string("which").value_or("");
        if (recordingGateActive())
            return errorReply(command.id, "Not during a take.");
        if (which == "recording_indicator") {
            if (!recordingIndicatorOutput_.enabled())
                return errorReply(command.id, "The tally LED is off: switch it on and save first.");
            recordingIndicatorOutput_.pulseCapture();
        } else if (which == "trigger_output") {
            if (!triggerOutput_.enabled())
                return errorReply(command.id, "The trigger output is off: switch it on and save first.");
            triggerOutput_.testPulse();
        } else {
            return errorReply(command.id, "test_output needs which=recording_indicator or which=trigger_output.");
        }
        return okReply(command.id, "\"which\":\"" + which + "\"");
    }
    if (command.name == "set_controls") {
        const auto base = command.string("base");
        std::optional<std::string> text = command.string("text");
        if (!base || base->empty())
            return errorReply(command.id, "set_controls needs base= (the revision you loaded).");
        // restore=true puts back the version Core last knew, when the file was replaced by a default.
        if (const auto restore = command.string("restore"); restore) {
            const auto wanted = boolFieldValue(*restore);
            if (!wanted)
                return errorReply(command.id, "restore must be true or false.");
            if (*wanted) {
                const hardware::ReplacedInfo replaced = hardware::configStore().replacedByDefault();
                if (!replaced.replaced)
                    return errorReply(command.id, "Nothing to restore: the file has not been replaced.");
                text = replaced.restoreText;
            }
        }
        // Or single keys: set.<section>.<key>=value, unset.<section>.<key>=true, unset.<section>=true.
        std::vector<hwconf::Edit> edits;
        if (const std::string problem = hwconf::parseEdits(command.fields, edits); !problem.empty())
            return errorReply(command.id, problem);
        if (text && !edits.empty())
            return errorReply(command.id, "Send either the whole file (text=) or single keys (set.<section>.<key>=).");
        if (!text && edits.empty())
            return errorReply(command.id, "set_controls needs text= (the whole file), restore=true, or set.<section>.<key>=value.");
        // A whole file, restored text included, gets the same checks as POST /api/config.
        if (std::string message; text && !checkHardwareConfigText(*text, &message))
            return errorReply(command.id, message);
        hardware::StoreFlags flags;
        flags.backup = true;   // WebUI and core.py saves keep <file>.bak; the IMU code does not
        const std::pair<const char *, bool *> flagFields[] = {
            { "dry_run", &flags.dryRun }, { "force", &flags.force }, { "confirm_merge", &flags.confirmMerge } };
        for (const auto &[name, flag] : flagFields) {
            if (const auto value = command.string(name); value) {
                const auto parsed = boolFieldValue(*value);
                if (!parsed)
                    return errorReply(command.id, std::string(name) + " must be true or false.");
                *flag = *parsed;
            }
        }
        const std::string by = command.string("by").value_or("api");
        const hardware::StoreResult result = edits.empty()
            ? hardware::configStore().replace(*base, *text, by, flags, hardwareConfigFacts())
            : hardware::configStore().edit(*base, edits, by, flags, hardwareConfigFacts());
        if (!result.ok)
            return errorReply(command.id, result.error);
        if (result.written) {
            controlsErrors_ = controlsErrorCount(result.issues);
            controlsWarnings_ = result.issues.size() - controlsErrors_.load();
            wakeControlsWorker();   // T39: the worker restarts what changed; this reply does not wait for it
            refreshBufferRequest();
        }
        std::ostringstream body;
        body << "\"revision\":\"" << escapeJson(result.revision) << "\""
             << ",\"written\":" << (result.written ? "true" : "false")
             << ",\"merged\":" << (result.merged ? "true" : "false")
             << ",\"needs_review\":" << (result.needsReview ? "true" : "false")
             << ",\"diff\":\"" << escapeJson(result.diff) << "\""
             << ",\"errors\":" << controlsErrorCount(result.issues)
             << ",\"issues\":" << controlsIssuesJson(result.issues)
             << ",\"apply\":\"" << (!result.written ? "" : recordingGateActive() ? "after_take" : "now") << "\"";
        if (flags.dryRun || result.needsReview)
            body << ",\"text\":\"" << escapeJson(result.text) << "\"";
        return okReply(command.id, body.str());
    }

    // The WebUI and touch buttons for the write buffer: buffer=<value> in [storage], through the store like set_controls
    // (revision, history, stale and lock refusals). Allowed while recording: it only affects the next take.
    if (command.name == "set_buffer_mode") {
        const auto value = command.string("value");
        if (!value || (*value != "frames" && *value != "ram"))
            return errorReply(command.id, "set_buffer_mode needs value=frames or value=ram.");
        hardware::HardwareConfigStore &store = hardware::configStore();
        const std::string base = command.string("base").value_or("");
        hardware::StoreFlags flags;
        flags.backup = true;
        flags.trusted = true;   // [storage] is text-mode only for set_controls; the value is checked above
        const hardware::StoreResult result = store.edit(base.empty() ? store.currentRevision() : base,
            { { hwconf::Edit::Op::Set, "storage", "buffer", *value } }, command.string("by").value_or("api"), flags, hardwareConfigFacts());
        if (!result.ok)
            return errorReply(command.id, result.error);
        if (result.written) {
            controlsErrors_ = controlsErrorCount(result.issues);
            controlsWarnings_ = result.issues.size() - controlsErrors_.load();
            wakeControlsWorker();
        }
        refreshBufferRequest();
        return okReply(command.id, "\"revision\":\"" + escapeJson(result.revision) + "\",\"written\":" +
            (result.written ? "true" : "false") + ",\"apply\":\"next_take\"," + bufferSettingMembers());
    }

    // frames_per_folder=<N>, split=off|on|auto and clip_merge=on|off in [storage], through the store like set_buffer_mode.
    // Allowed while recording: the split applies to the next take, clip_merge to the merge worker's next rename.
    // set_frames_per_folder takes value (0 = no split, else the part size, which turns the split on unless it is automatic)
    // and/or mode (off, on or auto).
    if (command.name == "set_frames_per_folder" || command.name == "set_clip_merge") {
        const bool fpf = command.name == "set_frames_per_folder";
        std::vector<hwconf::Edit> edits;
        if (fpf) {
            const auto v = command.string("value");
            const auto m = command.string("mode");
            if ((!v && !m) || (v && !framepath::framesPerFolderProblem(*v).empty()) ||
                (m && *m != "off" && *m != "on" && *m != "auto"))
                return errorReply(command.id, "set_frames_per_folder needs value=0 (one folder) or a whole number from 100 to 100000, or mode=off, on or auto.");
            const unsigned size = v ? static_cast<unsigned>(std::strtoul(v->c_str(), nullptr, 10)) : 0;
            if (size > 0)
                edits.push_back({ hwconf::Edit::Op::Set, "storage", "frames_per_folder", *v });
            if (m)
                edits.push_back({ hwconf::Edit::Op::Set, "storage", "split", *m });
            else if (v && size == 0)
                edits.push_back({ hwconf::Edit::Op::Set, "storage", "split", "off" });
            else if (bufferbudget::splitModeRequest().load(std::memory_order_acquire) != bufferbudget::SplitMode::Auto)
                edits.push_back({ hwconf::Edit::Op::Set, "storage", "split", "on" });
        } else {
            const auto enabled = command.string("enabled");
            if (!enabled || (*enabled != "true" && *enabled != "false" && *enabled != "1" && *enabled != "0"))
                return errorReply(command.id, "set_clip_merge needs enabled=true or enabled=false.");
            edits.push_back({ hwconf::Edit::Op::Set, "storage", "clip_merge", (*enabled == "true" || *enabled == "1") ? "on" : "off" });
        }
        hardware::HardwareConfigStore &store = hardware::configStore();
        const std::string base = command.string("base").value_or("");
        hardware::StoreFlags flags;
        flags.backup = true;
        flags.trusted = true;   // [storage] is text-mode only for set_controls; the value is checked above
        const hardware::StoreResult result = store.edit(base.empty() ? store.currentRevision() : base,
            edits, command.string("by").value_or("api"), flags, hardwareConfigFacts());
        if (!result.ok)
            return errorReply(command.id, result.error);
        if (result.written) {
            controlsErrors_ = controlsErrorCount(result.issues);
            controlsWarnings_ = result.issues.size() - controlsErrors_.load();
            wakeControlsWorker();
        }
        refreshBufferRequest();
        refreshLadderContext();
        if (!fpf && bufferbudget::clipMergeRequest().load())
            clipMerge("switch");
        return okReply(command.id, "\"revision\":\"" + escapeJson(result.revision) + "\",\"written\":" +
            (result.written ? "true" : "false") + ",\"apply\":\"" + (fpf ? "next_take" : "now") + "\"," +
            bufferSettingMembers() + clipMergeStateJson());
    }

    // The automatic storage pre-roll switch: preroll=on|off in [media], through the store like set_buffer_mode. The manual
    // storage_preroll command always works; this only decides Core start, card insert and format.
    if (command.name == "set_storage_preroll") {
        std::string value = command.string("value").value_or("");
        for (char &c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const char *text = (value == "on" || value == "true" || value == "1") ? "on"
            : (value == "off" || value == "false" || value == "0") ? "off" : nullptr;
        if (!text)
            return errorReply(command.id, "set_storage_preroll needs value=on or value=off.");
        hardware::HardwareConfigStore &store = hardware::configStore();
        const std::string base = command.string("base").value_or("");
        hardware::StoreFlags flags;
        flags.backup = true;
        flags.trusted = true;   // [media] is text-mode only for set_controls; the value is checked above
        const hardware::StoreResult result = store.edit(base.empty() ? store.currentRevision() : base,
            { { hwconf::Edit::Op::Set, "media", "preroll", text } }, command.string("by").value_or("api"), flags, hardwareConfigFacts());
        if (!result.ok)
            return errorReply(command.id, result.error);
        if (result.written) {
            controlsErrors_ = controlsErrorCount(result.issues);
            controlsWarnings_ = result.issues.size() - controlsErrors_.load();
            wakeControlsWorker();
        }
        refreshBufferRequest();
        return okReply(command.id, "\"revision\":\"" + escapeJson(result.revision) + "\",\"written\":" +
            (result.written ? "true" : "false") + "," + bufferSettingMembers());
    }

    if (command.name == "help")
        return okReply(command.id, "\"commands\":[\"get_state\",\"list_sensor_modes\",\"list_actions\",\"set_controls\",\"set_buffer_mode\",\"set_frames_per_folder\",\"set_clip_merge\",\"set_storage_preroll\",\"storage_preroll\",\"controls_last_input\",\"scan_i2c\",\"test_output\",\"set_iso\",\"set_iso_auto\",\"set_exposure_compensation\",\"set_exposure_metering\",\"set_fps\",\"set_shutter_us\",\"set_shutter_auto\",\"set_wb\",\"set_wb_auto\",\"set_resolution\",\"set_record_format\",\"set_cdng_compression\",\"set_cdng_log\",\"set_lossy_dng_ratio\",\"set_prores_profile\",\"set_prores_color_profile\",\"set_cdng_preview_color_profile\",\"set_tuning_file\",\"set_raw_bit_depth\",\"set_clear_hdr\",\"set_hdr_threshold_high\",\"set_hdr_threshold_low\",\"set_hdr_blend\",\"set_hdr_gain_adder\",\"set_h264_resolution\",\"set_timecode_mode\",\"set_conform_fps\",\"set_clip_name_template\",\"preview_clip_name\",\"set_fps_phase_lock\",\"set_media_trim\",\"set_preview_tdn\",\"set_stop_on_dropped_frame\",\"set_fps_speed_ramp\",\"set_af_mode\",\"set_af_range\",\"set_af_speed\",\"set_af_window\",\"set_photo_mode_enabled\",\"set_photo_long_exposure_enabled\",\"set_photo_bracketing_enabled\",\"set_photo_bracketing_ev\",\"set_photo_timer\",\"set_photo_burst\",\"set_photo_format\",\"set_photo_timelapse\",\"timelapse_start\",\"timelapse_stop\",\"set_focus_peaking_enabled\",\"set_focus_peaking_threshold\",\"set_focus_peaking_color\",\"set_zebra_enabled\",\"set_zebra_threshold\",\"set_false_color_enabled\",\"set_false_color_mode\",\"set_lut_preview_enabled\",\"set_lut_preview_file\",\"set_guides_enabled\",\"set_guides_type\",\"set_guides_thickness\",\"set_center_marker_enabled\",\"set_center_marker_type\",\"set_grayscale_enabled\",\"set_smpte_enabled\",\"set_anamorphic_desqueeze_enabled\",\"set_anamorphic_ratio\",\"set_external_monitor_enabled\",\"set_external_monitor_mode\",\"set_dual_sensor_enabled\",\"set_preview_source\",\"set_hdmi1_source\",\"set_record_cameras\",\"set_cam1_settings\",\"set_cam1_mode\",\"set_external_monitor_info_overlay\",\"set_external_monitor_orientation\",\"set_ui_orientation\",\"set_camera_controls_opacity\",\"set_camera_controls_mode\",\"set_date_time_overlay_enabled\",\"set_recording_frame_enabled\",\"set_frame_buffer_bar_enabled\",\"set_recording_red_timecode_enabled\",\"set_audio_recorded_outline_enabled\",\"set_camera_view_tap_record_enabled\",\"set_sound_recorder_enabled\",\"set_record_audio_enabled\",\"set_record_gyro_enabled\",\"set_imu_driver\",\"set_imu_orientation\",\"set_imu_sync_offset\",\"adjust_imu_sync_offset\",\"reset_imu_sync_offset\",\"set_imu_level_reference\",\"clear_imu_level_reference\",\"calibrate_gyro\",\"get_lens\",\"set_lens\",\"set_live_audio_monitoring_enabled\",\"set_audio_meter_enabled\",\"set_audio_input_device\",\"set_audio_output_device\",\"set_input_volume\",\"set_headphone_volume\",\"set_battery_type\",\"set_battery_capacity\",\"set_custom_battery_wh\",\"set_custom_battery_voltage\",\"set_sleep_mode\",\"set_favorites_order\",\"set_value_steps\",\"get_mode_ladder\",\"set_mode_ladder\",\"apply_time_zone\",\"apply_date_time\",\"set_fan_mode\",\"set_boot_config\",\"format_media\",\"eject_media\",\"mount_media\",\"run_media_speed_test\",\"start_sd_backup\",\"cancel_sd_backup\",\"capture_photo\",\"record_start\",\"record_stop\",\"preview_subscribe\",\"restart_system\",\"power_off_system\",\"shutdown\"]");

    if (command.name == "get_state") {
        const auto mediaWrite = camera_.mediaWriteStatus();
        // The watcher's latest probe; never touches the device.
        const MediaSnapshot mediaState = mediaSnapshot();
        const SharedUiSettingsSnapshot uiState = readSharedUiSettings();
        const bool soundRecording = soundRecordingActive();
        const bool recording = camera_.isRecording() || soundRecording || cam1OnlyTakeActive();
        // The lock's state as /api/state carries it (design §8.1): err_us is the last frame's grid error.
        const PhaseLockStatus phaseLockStatus = camera_.phaseLockStatus();
        std::ostringstream body;
        body << "\"state\":\"" << toString(camera_.state()) << "\""
             << ",\"standby\":" << (camera_.state() == CameraState::Standby ? "true" : "false")
             << ",\"recording\":" << (recording ? "true" : "false")
             << ",\"recording_error\":\"" << escapeJson(camera_.recordingError()) << "\""
             << ",\"recording_fault\":\"" << escapeJson(camera_.recordingFaultName()) << "\""
             << ",\"recording_has_dropped_frames\":" << (camera_.recordingHasDroppedFrames() ? "true" : "false")
             << ",\"recording_dropped_frames\":" << camera_.recordingDroppedFrames()
             << takeSlotMembers(camera_.takeSnapshot())
             << ",\"controls_errors\":" << controlsErrors_.load()
             << ",\"controls_warnings\":" << controlsWarnings_.load()
             << ",\"fps_phase_lock_active\":" << (phaseLockStatus.active ? "true" : "false")
             << ",\"fps_phase_lock_err_us\":" << jsonNumber(phaseLockStatus.errorUs, 1)
             << ",\"fps_phase_lock_dur_us\":" << phaseLockStatus.durationUs
             << ",\"fps_phase_lock_pushes\":" << phaseLockStatus.pushes
             << ",\"fps_phase_lock_saturated\":" << (phaseLockStatus.saturated ? "true" : "false")
             << ",\"fps_phase_lock_locked\":" << (phaseLockStatus.locked ? "true" : "false")
             << ",\"sound_recording\":" << (soundRecording ? "true" : "false")
             << ",\"timelapse_active\":" << (camera_.timelapseActive() ? "true" : "false")
             << ",\"timelapse_interval_seconds\":" << camera_.timelapseIntervalSeconds()
             << ",\"timelapse_shot_count\":" << camera_.timelapseShotCount()
             << ",\"still_exposure_active\":" << (camera_.stillExposureStatus().active ? "true" : "false")
             << ",\"still_exposure_remaining_seconds\":" << camera_.stillExposureStatus().remainingSeconds
             << ",\"photo_write_error\":\"" << escapeJson(camera_.photoWriteError()) << "\""
             << ",\"media_writes_pending\":" << (mediaWrite.pending ? "true" : "false")
             << ",\"media_write_revision\":" << mediaWrite.revision
             << ",\"sensor\":\"" << escapeJson(camera_.sensorName()) << "\""
             << "," << sensorBinningBody(camera_.sensorBinning())
             << ",\"sensor_mono\":" << (camera_.sensorMono() ? "true" : "false")
             << ",\"media_state\":\"" << mediaState.stateName() << "\""
             << ",\"media_alive\":" << (mediaState.mounted() ? "true" : "false")
             << ",\"lens\":" << lens_.summaryJson()
             << clipMergeStateJson()
             << "," << settingsBody(camera_.settings())
             << cam1StateMembers(cam1Client_, uiState, camera_.isRecording());
        return okReply(command.id, body.str());
    }

    if (command.name == "set_iso") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_iso requires value.");
        return camera_.setIso(static_cast<uint32_t>(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_exposure_compensation") {
        const auto value = command.number("value");
        if (!value || !std::isfinite(*value))
            return errorReply(command.id, "set_exposure_compensation requires a finite EV value.");
        return camera_.setExposureCompensation(*value)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_exposure_metering") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_exposure_metering requires value.");
        return camera_.setExposureMetering(*value)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_iso_auto") {
        // enabled=false locks: auto off at the gain in use (iso_actual).
        const auto enabled = command.string("enabled");
        return camera_.setIsoAuto(!enabled || *enabled == "true" || *enabled == "1")
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_fps") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_fps requires value.");
        // Dynamic resolution in a speed ramp: an FPS of another mode ends the take and starts the next one in that
        // mode (a new clip at the step; about a second without frames while the camera reconfigures). Not while
        // CAM1 records with it: its take would split on its own clock.
        if (camera_.ladderStepInTake(*value) && !(cam1Client_.configured() && cam1Client_.snapshot().recording)) {
            std::cerr << "ApertarCore Dynamic resolution: the ramp reaches " << *value
                      << " fps, another mode: a new clip at the step\n";
            ControlCommand stop;
            stop.name = "record_stop";
            const std::string stopped = handleCommandLocal(stop);
            if (!jsonkeys::boolOf(stopped, "ok").value_or(false))
                return errorReply(command.id, "Dynamic resolution: the take did not stop for the step: " +
                                                  jsonkeys::stringOf(stopped, "error").value_or("unknown error"));
            if (!camera_.setFps(*value))
                return errorReply(command.id, camera_.lastError());
            ControlCommand start;
            start.name = "record_start";
            const std::string started = handleCommandLocal(start);
            if (!jsonkeys::boolOf(started, "ok").value_or(false))
                return errorReply(command.id, "Dynamic resolution: the camera moved to the new mode, but the next clip "
                                              "did not start: " + jsonkeys::stringOf(started, "error").value_or("unknown error"));
            return okReply(command.id, settingsBody(camera_.settings()));
        }
        return camera_.setFps(*value)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_shutter_us") {
        const auto value = command.number("value");
        if (!value || !std::isfinite(*value) || *value < 1 || *value > 30'000'000)
            return errorReply(command.id, "set_shutter_us requires value.");
        return camera_.setShutterUs(static_cast<uint32_t>(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_shutter_auto") {
        return camera_.setShutterAuto()
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_wb") {
        const auto kelvin = command.number("kelvin");
        if (!kelvin)
            return errorReply(command.id, "set_wb requires kelvin.");
        return camera_.setWhiteBalanceKelvin(static_cast<uint32_t>(*kelvin))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_wb_auto") {
        return camera_.setWhiteBalanceAuto()
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_resolution") {
        const auto width = command.number("width");
        const auto height = command.number("height");
        if (!width || !height)
            return errorReply(command.id, "set_resolution requires width and height.");

        Resolution resolution{static_cast<uint32_t>(*width), static_cast<uint32_t>(*height)};
        return camera_.setResolution(resolution)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_record_format") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_record_format requires value.");

        const std::string normalized = normalizeRecordingFormatValue(*value);
        if (normalized.empty())
            return errorReply(command.id, "Unsupported recording format value.");
        const RecordingFormat format = recordingFormatFromNormalizedValue(normalized);
        return camera_.setRecordingFormat(format)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_cdng_compression") {
        const auto value = command.string("value");
        if (!value || (*value != "none" && *value != "lossless_jpeg"))
            return errorReply(command.id, "Compression must be none or lossless_jpeg.");
        const auto compression = *value == "lossless_jpeg"
            ? CdngCompression::LosslessJpeg : CdngCompression::Uncompressed;
        return camera_.setCdngCompression(compression)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_cdng_log") {
        const auto value = command.string("value");
        CdngLog log = CdngLog::Off;
        if (!value || !cdngLogFromString(*value, log))
            return errorReply(command.id, "Log must be off or on.");
        return camera_.setCdngLog(log)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_lossy_dng_ratio") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_lossy_dng_ratio requires value.");
        return camera_.setLossyDngRatio(lossyDngRatioFromString(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_cdng_preview_color_profile") {
        const auto value = command.string("value");
        ProresColorProfile profile = ProresColorProfile::Standard;
        if (value && (*value == "next" || *value == "previous"))
            profile = steppedColorProfile(camera_.settings().cdngPreviewColorProfile, *value == "next");
        else if (!value || !parsePreviewColorProfile(*value, profile))
            return errorReply(command.id, "Preview profile must be standard, arri_logc4, sony_slog3, davinci_intermediate, p3_d60_linear, next or previous.");
        return camera_.setCdngPreviewColorProfile(profile) ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_prores_color_profile") {
        const auto value = command.string("value");
        ProresColorProfile profile = ProresColorProfile::Standard;
        if (value && (*value == "next" || *value == "previous"))
            profile = steppedColorProfile(camera_.settings().proresColorProfile, *value == "next");
        else if (!value || !parseProresColorProfile(*value, profile))
            return errorReply(command.id, "ProRes colour must be standard, arri_logc4, sony_slog3, davinci_intermediate, p3_d60_linear, next or previous.");
        return camera_.setProresColorProfile(profile) ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_prores_profile") {
        const auto value = command.string("value");
        if (!value || (*value != "proxy" && *value != "lt" && *value != "422" && *value != "hq"))
            return errorReply(command.id, "ProRes profile must be proxy, lt, 422 or hq.");
        const auto profile = *value == "proxy" ? ProresProfile::Proxy : *value == "lt" ? ProresProfile::LT
            : *value == "hq" ? ProresProfile::HQ : ProresProfile::Standard;
        return camera_.setProresProfile(profile) ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_tuning_file") {
        const auto value = command.string("path");
        if (!value)
            return errorReply(command.id, "set_tuning_file requires path.");
        return camera_.setTuningFile(*value)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_raw_bit_depth") {
        uint32_t bitDepth = 12;
        if (const auto value = command.number("value")) {
            bitDepth = *value == 8.0 ? 8u : (*value == 10.0 ? 10u : (*value == 16.0 ? 16u : 12u));
        } else if (const auto value = command.string("value")) {
            bitDepth = parseRawBitDepthValue(*value);
        } else {
            return errorReply(command.id, "set_raw_bit_depth requires value.");
        }

        return camera_.setRawBitDepth(bitDepth)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_clear_hdr") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_clear_hdr requires enabled.");
        return camera_.setClearHdr(*enabled == "true" || *enabled == "1")
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    struct HdrKnobCommand {
        const char *name;
        bool (CameraController::*setter)(uint32_t);
    };
    static const HdrKnobCommand kHdrKnobCommands[] = {
        {"set_hdr_threshold_high", &CameraController::setHdrThresholdHigh},
        {"set_hdr_threshold_low", &CameraController::setHdrThresholdLow},
        {"set_hdr_blend", &CameraController::setHdrBlend},
        {"set_hdr_gain_adder", &CameraController::setHdrGainAdder},
    };
    for (const HdrKnobCommand &knob : kHdrKnobCommands) {
        if (command.name != knob.name)
            continue;
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, std::string(knob.name) + " requires value.");
        if (*value < 0.0)
            return errorReply(command.id, std::string(knob.name) + " must be zero or more.");
        return (camera_.*knob.setter)(static_cast<uint32_t>(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_h264_resolution") {
        const auto width = command.number("width");
        const auto height = command.number("height");
        if (!width || !height)
            return errorReply(command.id, "set_h264_resolution requires width and height.");

        Resolution resolution{static_cast<uint32_t>(*width), static_cast<uint32_t>(*height)};
        return camera_.setH264Resolution(resolution)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_media_trim") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_media_trim requires enabled.");
        const bool on = *enabled == "true" || *enabled == "1";
        if (!camera_.setMediaTrimEnabled(on))
            return errorReply(command.id, camera_.lastError());
        mediaTrimSetting_.store(on);
        return okReply(command.id, settingsBody(camera_.settings()));
    }

    if (command.name == "set_preview_tdn") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_preview_tdn requires enabled.");
        return camera_.setPreviewTdn(*enabled == "true" || *enabled == "1")
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_stop_on_dropped_frame") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_stop_on_dropped_frame requires enabled.");
        const bool on = *enabled == "true" || *enabled == "1";
        if (!camera_.setStopOnDroppedFrame(on))
            return errorReply(command.id, camera_.lastError());
        stopOnDroppedFrameSetting_.store(on);
        return okReply(command.id, settingsBody(camera_.settings()));
    }

    if (command.name == "set_fps_phase_lock") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_fps_phase_lock requires enabled.");
        return camera_.setFpsPhaseLock(*enabled == "true" || *enabled == "1")
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_fps_speed_ramp") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_fps_speed_ramp requires enabled.");
        // shutter: "angle" (default, motion blur constant) or "exposure" (brightness constant).
        const auto shutter = command.string("shutter");
        const bool keepExposure = shutter ? (*shutter == "exposure") : camera_.settings().fpsSpeedRampKeepExposure;
        // audio: "real" (the WAV only) or "stretch" (experimental: also the WAV conformed to the clip).
        const auto audio = command.string("audio");
        const bool stretchAudio = audio ? (*audio == "stretch") : camera_.settings().fpsSpeedRampStretchAudio;
        // after: "stay" (the ramped FPS stays when the take stops) or "return" (back to the start FPS).
        const auto after = command.string("after");
        const bool returnAfter = after ? (*after == "return") : camera_.settings().fpsSpeedRampReturn;
        return camera_.setFpsSpeedRamp(*enabled == "true" || *enabled == "1", keepExposure, stretchAudio, returnAfter)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_clip_name_template") {
        // value: the template string (src/util/ClipName.hpp); a missing {clip} is appended and reported.
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_clip_name_template requires value.");
        const auto parsed = apertar::clipname::parse(*value);
        if (!parsed.ok)
            return errorReply(command.id, parsed.error);
        if (!secondaryRole() && cam1Client_.configured()) {   // one length rule with cam1 configured (design 6.2)
            const auto two = apertar::clipname::parseForTwoCameras(*value);
            if (!two.ok && two.error == std::string(apertar::clipname::kTwoCameraNameTooLong))
                return errorReply(command.id, two.error);
        }
        std::string stored;
        if (!camera_.setClipNameTemplate(*value, &stored))
            return errorReply(command.id, camera_.lastError());
        const CaptureSettings settings = camera_.settings();
        return okReply(command.id, settingsBody(settings) +
            ",\"corrected\":" + (parsed.corrected ? "true" : "false") +
            ",\"example\":\"" + escapeJson(settings.clipNameExample) + "\"");
    }

    if (command.name == "preview_clip_name") {
        // value: a template (the saved one when absent or empty). The next clip's name, no side effects.
        const std::string value = command.string("value").value_or("");
        std::string example;
        std::string error;
        if (!secondaryRole() && cam1Client_.configured()) {
            // Cam1 configured (design 6.2 The preview calls): the name the take will get, with {cam} and one number for
            // both names; camera=cam1 gives the name the primary will send cam1, built from cam1.settings.
            const auto plain = apertar::clipname::parse(value.empty() ? camera_.settings().clipNameTemplate : value);
            if (!plain.ok)
                return errorReply(command.id, plain.error);
            const ControlClient::Snapshot cam1 = cam1Client_.snapshot();
            const clipname::TwoNames names = camera_.twoCameraClipNames(cam1names::partnerFrom(cam1.settings, cam1.sensor),
                                                                        takeClockUs(CLOCK_REALTIME), plain.normalized);
            if (!names.ok)
                return errorReply(command.id, names.error);
            example = command.string("camera").value_or("") == "cam1" ? names.cam1 : names.cam0;
        } else if (!camera_.previewClipName(value, &example, &error))
            return errorReply(command.id, error);
        const auto parsed = apertar::clipname::parse(value.empty() ? camera_.settings().clipNameTemplate : value);
        return okReply(command.id, "\"example\":\"" + escapeJson(example) + "\",\"template\":\"" +
            escapeJson(parsed.normalized) + "\",\"corrected\":" + (parsed.corrected ? "true" : "false"));
    }

    if (command.name == "set_conform_fps") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_conform_fps requires value.");
        return camera_.setConformFps(*value)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_timecode_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_timecode_mode requires value.");

        // target=files: the timecode written into the clips and the audio (DNG, MLV, ProRes, H.264,
        // WAV); target=ui: the one the screens show (UI.conf); no target: both, as before.
        const std::string target = command.string("target").value_or("both");
        if (target != "both" && target != "ui" && target != "files")
            return errorReply(command.id, "set_timecode_mode target must be ui, files or both.");

        const TimecodeMode mode = (*value == "rec_run") ? TimecodeMode::RecRun : TimecodeMode::FreeRun;
        if (target != "ui" && !camera_.setTimecodeMode(mode))
            return errorReply(command.id, camera_.lastError());

        // UI.conf fileTimecodeSeparate: true once the operator sets the file timecode apart (ui or files),
        // false again by a change of both; a camera that never sets it apart gets no key.
        if (target != "files") {
            std::vector<std::pair<std::string, std::string>> updates = {
                { "timecodeMode", mode == TimecodeMode::RecRun ? "Rec Run" : "Free Run" }
            };
            if (target == "ui")
                updates.emplace_back("fileTimecodeSeparate", "true");
            else if (readSharedUiSettings().fileTimecodeSeparate)
                updates.emplace_back("fileTimecodeSeparate", "false");
            (void)updateSharedUiGeneralSettings(updates);
        } else {
            (void)updateSharedUiGeneralSettings({ { "fileTimecodeSeparate", "true" } });
        }
        return okReply(command.id, settingsBody(camera_.settings()));
    }

    if (command.name == "set_af_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_af_mode requires value.");
        return camera_.setAutofocusMode(autofocusModeFromCommandValue(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_af_range") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_af_range requires value.");
        return camera_.setAutofocusRange(autofocusRangeFromCommandValue(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_af_speed") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_af_speed requires value.");
        return camera_.setAutofocusSpeed(autofocusSpeedFromCommandValue(*value))
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    if (command.name == "set_af_window") {
        const auto x = command.number("x");
        const auto y = command.number("y");
        const auto width = command.number("width");
        const auto height = command.number("height");
        if (!x || !y || !width || !height)
            return errorReply(command.id, "set_af_window requires x, y, width, and height.");
        return camera_.setAutofocusWindow(*x, *y, *width, *height)
            ? okReply(command.id, settingsBody(camera_.settings()))
            : errorReply(command.id, camera_.lastError());
    }

    // enabled=toggle flips what UI.conf holds now (a key not written yet counts as its default).
    auto handleUiToggle = [this, &command](const char *name, const char *settingKey,
                                           bool SharedUiSettingsSnapshot::*current) -> std::optional<std::string> {
        if (command.name != name)
            return std::nullopt;

        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, std::string(name) + " requires enabled (true, false or toggle).");

        const bool value = *enabled == "toggle" ? !(readSharedUiSettings().*current)
                                                : (*enabled == "true" || *enabled == "1");
        if (!updateSharedUiGeneralSettings({ { settingKey, value ? "true" : "false" } }))
            return errorReply(command.id, "Could not update shared UI settings.");

        refreshLadderContext();
        return okReply(command.id, settingsBody(camera_.settings()));
    };

    if (const auto reply = handleUiToggle("set_focus_peaking_enabled", "focusPeakingEnabled", &SharedUiSettingsSnapshot::focusPeakingEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_zebra_enabled", "zebraEnabled", &SharedUiSettingsSnapshot::zebraEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_false_color_enabled", "falseColorEnabled", &SharedUiSettingsSnapshot::falseColorEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_lut_preview_enabled", "lutPreviewEnabled", &SharedUiSettingsSnapshot::lutPreviewEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_guides_enabled", "guidesEnabled", &SharedUiSettingsSnapshot::guidesEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_center_marker_enabled", "centerMarkerEnabled", &SharedUiSettingsSnapshot::centerMarkerEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_grayscale_enabled", "grayscaleEnabled", &SharedUiSettingsSnapshot::grayscaleEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_smpte_enabled", "smpteEnabled", &SharedUiSettingsSnapshot::smpteEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_anamorphic_desqueeze_enabled", "anamorphicDesqueezeEnabled", &SharedUiSettingsSnapshot::anamorphicDesqueezeEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_external_monitor_enabled", "externalMonitorEnabled", &SharedUiSettingsSnapshot::externalMonitorEnabled))
        return *reply;
    if (command.name == "set_sound_recorder_enabled") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_sound_recorder_enabled requires enabled.");

        const bool value = (*enabled == "true" || *enabled == "1");
        if (value && detectAudioDevices().inputOptions.empty())
            return errorReply(command.id, "Sound Recorder requires an audio input device.");

        std::vector<std::pair<std::string, std::string>> updates{
            { "soundRecorderEnabled", value ? "true" : "false" },
        };
        if (value) {
            camera_.stopTimelapse();
            if (!camera_.setStillExposureMode(false, readSharedUiSettings().photoLongExposureEnabled))
                return errorReply(command.id, camera_.lastError());
            updates.emplace_back("photoModeEnabled", "false");
            updates.emplace_back("photoTimelapse", "Off");
        }

        if (!updateSharedUiGeneralSettings(updates))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, settingsBody(camera_.settings()));
    }
    if (command.name == "set_capture_mode") {
        const auto mode = command.string("value").value_or("");
        if (mode != "clip" && mode != "still" && mode != "timelapse")
            return errorReply(command.id, "Capture mode must be clip, still or timelapse.");
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive())
            return errorReply(command.id, "Stop capture before changing mode.");
        const auto current = readSharedUiSettings();
        const auto ui = readSharedUiGeneralSettingsMap();
        std::string interval = "Off";
        if (mode == "timelapse") {
            interval = current.photoTimelapse;
            if (interval == "Off") {
                const auto saved = ui.find("lastPhotoTimelapse");
                interval = saved == ui.end() ? "5s" : normalizePhotoTimelapseValue(saved->second);
            }
            if (interval == "Off") interval = "5s";
        }
        const bool still = mode != "clip";
        const std::string format = mode == "timelapse" && !photoFormatIsTimelapseSafeValue(current.photoFormat)
            ? "DNG" : current.photoFormat;
        const auto previous = camera_.settings();
        if (!camera_.setStillExposureMode(still, current.photoLongExposureEnabled, photoTimelapseSecondsFromValue(interval)))
            return errorReply(command.id, camera_.lastError());
        std::vector<std::pair<std::string,std::string>> updates{
            {"photoModeEnabled", still ? "true" : "false"}, {"photoTimelapse", interval},
            {"photoFormat", format}, {"soundRecorderEnabled", "false"}
        };
        if (current.photoTimelapse != "Off") updates.emplace_back("lastPhotoTimelapse", current.photoTimelapse);
        if (mode == "timelapse") updates.emplace_back("lastPhotoTimelapse", interval);
        if (!updateSharedUiGeneralSettings(updates)) {
            camera_.applyCapturePreset(previous);
            return errorReply(command.id, "Could not save capture mode.");
        }
        return okReply(command.id, settingsBody(camera_.settings()) +
            ",\"photo_timelapse\":\"" + escapeJson(interval) + "\",\"photo_format\":\"" + escapeJson(format) + "\"");
    }
    if (command.name == "set_photo_mode_enabled") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_photo_mode_enabled requires enabled.");

        const bool value = (*enabled == "true" || *enabled == "1");
        if (!value)
            camera_.stopTimelapse();

        const SharedUiSettingsSnapshot currentUi = readSharedUiSettings();
        const CaptureSettings previous = camera_.settings();
        if (!camera_.setStillExposureMode(value, currentUi.photoLongExposureEnabled,
                                          photoTimelapseSecondsFromValue(currentUi.photoTimelapse)))
            return errorReply(command.id, camera_.lastError());
        std::vector<std::pair<std::string, std::string>> updates{
            { "photoModeEnabled", value ? "true" : "false" },
            { "photoTimelapse", value ? currentUi.photoTimelapse : "Off" },
        };
        if (value)
            updates.emplace_back("soundRecorderEnabled", "false");

        if (!updateSharedUiGeneralSettings(updates)) {
            camera_.applyCapturePreset(previous);
            return errorReply(command.id, "Could not update shared UI settings.");
        }
        return okReply(command.id, settingsBody(camera_.settings()));
    }
    if (command.name == "set_photo_bracketing_enabled") {
        const auto enabled = command.string("enabled");
        if (!enabled || (*enabled != "true" && *enabled != "false" && *enabled != "1" && *enabled != "0"))
            return errorReply(command.id, "set_photo_bracketing_enabled requires enabled=true or false.");
        const bool value = *enabled == "true" || *enabled == "1";
        auto next = camera_.settings();
        next.bracketingEnabled = value;
        if (!camera_.applyCapturePreset(next, [&] {
                return updateSharedUiGeneralSettings({{"photoBracketingEnabled", value ? "true" : "false"}});
            })) return errorReply(command.id, camera_.lastError());
        return okReply(command.id, settingsBody(camera_.settings()));
    }
    if (command.name == "set_photo_bracketing_ev") {
        const auto value = command.number("value");
        if (!value || !std::isfinite(*value) || *value < 1.0 / 3.0 - 0.0001 || *value > 3.0)
            return errorReply(command.id, "Bracket EV offset must be between 1/3 and 3 EV.");
        auto next = camera_.settings();
        next.bracketingEv = std::round(*value * 3.0) / 3.0;
        if (!camera_.applyCapturePreset(next, [&] {
                return updateSharedUiGeneralSettings({{"photoBracketingEv", compactNumber(next.bracketingEv)}});
            })) return errorReply(command.id, camera_.lastError());
        return okReply(command.id, settingsBody(camera_.settings()));
    }
    if (command.name == "set_photo_long_exposure_enabled") {
        const auto enabled = command.string("enabled");
        if (!enabled)
            return errorReply(command.id, "set_photo_long_exposure_enabled requires enabled.");
        const bool value = *enabled == "true" || *enabled == "1";
        const auto current = readSharedUiSettings();
        auto next = camera_.settings();
        next.photoModeEnabled = current.photoModeEnabled;
        next.longExposureEnabled = value;
        next.timelapseExposureLimitUs = next.photoModeEnabled
            ? timelapseExposureLimitUs(photoTimelapseSecondsFromValue(current.photoTimelapse)) : 0;
        if (!camera_.applyCapturePreset(next, [&] {
                return updateSharedUiGeneralSettings({{"photoLongExposureEnabled", value ? "true" : "false"}});
            }))
            return errorReply(command.id, camera_.lastError());
        return okReply(command.id, settingsBody(camera_.settings()));
    }
    if (const auto reply = handleUiToggle("set_date_time_overlay_enabled", "dateTimeOverlayEnabled", &SharedUiSettingsSnapshot::dateTimeOverlayEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_recording_frame_enabled", "recordingFrameEnabled", &SharedUiSettingsSnapshot::recordingFrameEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_frame_buffer_bar_enabled", "frameBufferBarEnabled", &SharedUiSettingsSnapshot::frameBufferBarEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_recording_red_timecode_enabled", "recordingRedTimecodeEnabled", &SharedUiSettingsSnapshot::recordingRedTimecodeEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_audio_recorded_outline_enabled", "audioRecordedOutlineEnabled", &SharedUiSettingsSnapshot::audioRecordedOutlineEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_camera_view_tap_record_enabled", "cameraViewTapRecordEnabled", &SharedUiSettingsSnapshot::cameraViewTapRecordEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_dual_sensor_enabled", "dualSensorEnabled", &SharedUiSettingsSnapshot::dualSensorEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_record_audio_enabled", "recordAudioEnabled", &SharedUiSettingsSnapshot::recordAudioEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_record_gyro_enabled", "recordGyroEnabled", &SharedUiSettingsSnapshot::recordGyroEnabled))
        return *reply;
    if (command.name == "set_imu_driver") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_imu_driver requires value.");

        std::string errorMessage;
        if (!Mpu6050RecordingSession::setConfiguredDriver(*value, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "set_imu_orientation") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_imu_orientation requires value.");

        std::string errorMessage;
        if (!Mpu6050RecordingSession::setConfiguredOrientation(*value, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "set_imu_sync_offset") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_imu_sync_offset requires value.");

        std::string errorMessage;
        if (!Mpu6050RecordingSession::setConfiguredSyncOffsetMs(*value, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "adjust_imu_sync_offset") {
        const auto delta = command.number("delta");
        if (!delta)
            return errorReply(command.id, "adjust_imu_sync_offset requires delta.");

        const auto imu = Mpu6050RecordingSession::configuredSensorSnapshot(false);
        std::string errorMessage;
        if (!Mpu6050RecordingSession::setConfiguredSyncOffsetMs(imu.syncOffsetMs + *delta, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "reset_imu_sync_offset") {
        std::string errorMessage;
        if (!Mpu6050RecordingSession::setConfiguredSyncOffsetMs(0.0, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "set_imu_level_reference") {
        std::string errorMessage;
        if (!Mpu6050RecordingSession::setConfiguredLevelReference(&errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "clear_imu_level_reference") {
        std::string errorMessage;
        if (!Mpu6050RecordingSession::clearConfiguredLevelReference(&errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, imuStatusBody(false));
    }
    if (command.name == "get_lens")
        return okReply(command.id, lensBody());
    if (command.name == "set_lens")
        return handleSetLens(command);
    if (command.name == "calibrate_gyro") {
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive())
            return errorReply(command.id, "Stop recording before calibrating gyro.");

        const double seconds = command.number("seconds").value_or(2.5);
        Mpu6050RecordingSession::CalibrationResult result;
        std::string errorMessage;
        if (!Mpu6050RecordingSession::calibrateConfiguredSensor(seconds, &result, &errorMessage))
            return errorReply(command.id, errorMessage);

        std::ostringstream body;
        body << "\"gyro_calibrated\":true"
             << ",\"samples\":" << result.sampleCount
             << ",\"gyro_bias_x\":" << jsonNumber(result.gyroBiasXRaw, 3)
             << ",\"gyro_bias_y\":" << jsonNumber(result.gyroBiasYRaw, 3)
             << ",\"gyro_bias_z\":" << jsonNumber(result.gyroBiasZRaw, 3)
             << ",\"config_path\":\"" << escapeJson(result.configPath) << "\"";
        return okReply(command.id, body.str());
    }
    if (const auto reply = handleUiToggle("set_live_audio_monitoring_enabled", "liveAudioMonitoringEnabled", &SharedUiSettingsSnapshot::liveAudioMonitoringEnabled))
        return *reply;
    if (const auto reply = handleUiToggle("set_audio_meter_enabled", "audioMeterEnabled", &SharedUiSettingsSnapshot::audioMeterEnabled))
        return *reply;

    if (command.name == "set_focus_peaking_threshold") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_focus_peaking_threshold requires value.");
        const double clampedValue = std::clamp(*value, 0.0, 1.0);
        if (!updateSharedUiGeneralSettings({ { "focusPeakingThreshold", jsonNumber(clampedValue, 2) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"focus_peaking_threshold\":" + jsonNumber(clampedValue, 2));
    }

    if (command.name == "set_focus_peaking_color") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_focus_peaking_color requires value.");

        const std::string normalized = normalizeFocusPeakingColorValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported focus peaking color.");
        if (!updateSharedUiGeneralSettings({ { "focusPeakingColor", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"focus_peaking_color\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_zebra_threshold") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_zebra_threshold requires value.");
        const double clampedValue = std::clamp(*value, 0.0, 1.0);
        if (!updateSharedUiGeneralSettings({ { "zebraThreshold", jsonNumber(clampedValue, 2) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"zebra_threshold\":" + jsonNumber(clampedValue, 2));
    }

    if (command.name == "set_false_color_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_false_color_mode requires value.");

        const std::string normalized = normalizeFalseColorModeLabel(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported false color mode.");
        const int modeValue = falseColorModeValueFromLabel(normalized);
        if (!updateSharedUiGeneralSettings({ { "falseColorMode", std::to_string(modeValue) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"false_color_mode\":" + std::to_string(modeValue));
    }

    if (command.name == "set_lut_preview_file") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_lut_preview_file requires value.");

        std::string trimmedValue = trimAscii(*value);
        if (trimmedValue.empty()) {
            if (!updateSharedUiGeneralSettings({ { "lutPreviewFile", "" } }))
                return errorReply(command.id, "Could not update shared UI settings.");
            return okReply(command.id, "\"lut_preview_file\":\"\"");
        }

        if (!lutPreviewFileAllowed(options_.mediaRoot, trimmedValue)) {
            // No listed path: a file name, part of one, next or previous (resolveLutPreviewFile).
            if (trimmedValue.find('/') != std::string::npos)
                return errorReply(command.id, "Unsupported LUT preview file.");
            std::string why;
            const auto resolved = resolveLutPreviewFile(options_.mediaRoot, readSharedUiSettings().lutPreviewFile,
                                                        trimmedValue, &why);
            if (!resolved)
                return errorReply(command.id, why);
            trimmedValue = *resolved;
        }

        std::error_code ec;
        const std::filesystem::path canonical = std::filesystem::weakly_canonical(trimmedValue, ec);
        const std::string normalized = ec
            ? std::filesystem::path(trimmedValue).lexically_normal().string()
            : canonical.string();

        if (!updateSharedUiGeneralSettings({ { "lutPreviewFile", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"lut_preview_file\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_guides_type") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_guides_type requires value.");

        const std::string normalized = normalizeGuidesTypeValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported guides type.");
        if (!updateSharedUiGeneralSettings({ { "guidesType", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"guides_type\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_guides_thickness") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_guides_thickness requires value.");
        const int clampedValue = static_cast<int>(std::clamp(std::llround(*value), 1ll, 4ll));
        if (!updateSharedUiGeneralSettings({ { "guidesThickness", std::to_string(clampedValue) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"guides_thickness\":" + std::to_string(clampedValue));
    }

    if (command.name == "set_center_marker_type") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_center_marker_type requires value.");

        const std::string normalized = normalizeCenterMarkerTypeValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported center marker type.");
        if (!updateSharedUiGeneralSettings({ { "centerMarkerType", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"center_marker_type\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_anamorphic_ratio") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_anamorphic_ratio requires value.");

        const std::string normalized = normalizeAnamorphicRatioValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported anamorphic ratio.");
        if (!updateSharedUiGeneralSettings({ { "anamorphicRatio", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"anamorphic_ratio\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_external_monitor_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_external_monitor_mode requires value.");

        const std::string normalized = normalizeExternalMonitorModeValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported external monitor mode.");
        if (!updateSharedUiGeneralSettings({ { "externalMonitorMode", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"external_monitor_mode\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_preview_source") {
        // swap=true (no value) swaps HDMI 0's view only; HDMI 1's half is T71's.
        if (const auto swap = command.string("swap"); swap && (*swap == "true" || *swap == "1")) {
            const std::string swapped = apertar::dualsettings::swapPreviewSource(readSharedUiSettings().previewSource);
            if (!updateSharedUiGeneralSettings({ { "previewSource", swapped } }))
                return errorReply(command.id, "Could not update shared UI settings.");
            return okReply(command.id, "\"preview_source\":\"" + escapeJson(swapped) + "\"");
        }
        // value, wipe, wipe_direction, stack and opacity: any subset; all are checked before any is written.
        const auto value = command.string("value");
        const auto wipeText = command.string("wipe");
        const auto directionText = command.string("wipe_direction");
        const auto stackText = command.string("stack");
        const auto opacityText = command.string("opacity");
        if (!value && !wipeText && !directionText && !stackText && !opacityText)
            return errorReply(command.id, "set_preview_source requires value.");

        std::vector<std::pair<std::string, std::string>> updates;
        if (value) {
            const std::string normalized = apertar::dualsettings::normalizePreviewSource(*value);
            if (trimAscii(*value) != normalized)
                return errorReply(command.id, "Unsupported preview source.");
            updates.push_back({ "previewSource", normalized });
        }
        if (wipeText) {
            const auto wipe = apertar::dualsettings::parsePercent(*wipeText);
            if (!wipe)
                return errorReply(command.id, "Wipe must be 0 to 100.");
            updates.push_back({ "previewWipe", std::to_string(*wipe) });
        }
        if (directionText) {
            const auto direction = apertar::dualsettings::parseWipeDirection(*directionText);
            if (!direction)
                return errorReply(command.id, "Wipe direction must be horizontal or vertical.");
            updates.push_back({ "previewWipeDirection", *direction });
        }
        if (stackText) {
            const auto stack = apertar::dualsettings::parseStackFlag(*stackText);
            if (!stack)
                return errorReply(command.id, "Stack must be true or false.");
            updates.push_back({ "previewStack", *stack ? "true" : "false" });
        }
        if (opacityText) {
            const auto opacity = apertar::dualsettings::parsePercent(*opacityText);
            if (!opacity)
                return errorReply(command.id, "Opacity must be 0 to 100.");
            updates.push_back({ "previewOpacity", std::to_string(*opacity) });
        }
        if (!updateSharedUiGeneralSettings(updates))
            return errorReply(command.id, "Could not update shared UI settings.");

        const SharedUiSettingsSnapshot ui = readSharedUiSettings();
        return okReply(command.id, "\"preview_source\":\"" + escapeJson(ui.previewSource) + "\""
                                       + ",\"preview_wipe\":" + std::to_string(ui.previewWipe)
                                       + ",\"preview_wipe_direction\":\"" + (ui.previewWipeDirection == "Vertical" ? "vertical" : "horizontal") + "\""
                                       + ",\"preview_stack\":" + (ui.previewStack ? "true" : "false")
                                       + ",\"preview_opacity\":" + std::to_string(ui.previewOpacity));
    }

    if (command.name == "set_hdmi1_source") {
        // HDMI 1's view while dual sensor is on (design §5.4); the six labels of set_preview_source, strict.
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_hdmi1_source requires value.");

        const std::string normalized = apertar::dualsettings::normalizePreviewSource(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported HDMI 1 view.");
        if (!updateSharedUiGeneralSettings({ { "hdmi1Source", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"hdmi1_source\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_record_cameras") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_record_cameras requires value.");

        const std::string normalized = apertar::dualsettings::normalizeRecordCameras(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported shooting mode.");
        if (!updateSharedUiGeneralSettings({ { "recordCameras", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"record_cameras\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_cam1_settings") {
        // The shared controls as a comma list; stored in the fixed order (tokens trimmed, "" = none shared).
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_cam1_settings requires value.");

        const auto canonical = apertar::dualsettings::canonicalCam1Settings(*value);
        if (!canonical)
            return errorReply(command.id, "Unsupported CAM1 settings mode.");
        std::vector<std::pair<std::string, std::string>> updates = { { "cam1Settings", *canonical } };
        // Resolution going from not shared to shared puts cam1's mode back on "Closest to Cam 0".
        if (apertar::dualsettings::cam1SettingsHasResolution(*canonical)
            && !apertar::dualsettings::cam1SettingsHasResolution(readSharedUiSettings().cam1Settings))
            updates.emplace_back("cam1Mode", apertar::dualsettings::kCam1Modes[0]);
        if (!updateSharedUiGeneralSettings(updates))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"cam1_settings\":\"" + escapeJson(*canonical) + "\"");
    }

    if (command.name == "set_cam1_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_cam1_mode requires value.");

        const std::string normalized = apertar::dualsettings::normalizeCam1Mode(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported CAM1 mode.");
        if (!updateSharedUiGeneralSettings({ { "cam1Mode", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"cam1_mode\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_external_monitor_info_overlay") {
        // value On|Off, or enabled true|false like the other on/off settings
        std::optional<std::string> value = command.string("value");
        if (!value) {
            if (const auto enabled = command.string("enabled"))
                value = (*enabled == "true" || *enabled == "1") ? "On" : "Off";
        }
        if (!value)
            return errorReply(command.id, "set_external_monitor_info_overlay takes value (On or Off) or enabled (true or false).");

        const std::string normalized = normalizeExternalMonitorInfoOverlayValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "set_external_monitor_info_overlay takes value On or Off.");
        if (!updateSharedUiGeneralSettings({ { "externalMonitorInfoOverlay", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"external_monitor_info_overlay\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_external_monitor_orientation") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_external_monitor_orientation requires value.");

        const std::string normalized = normalizeExternalMonitorOrientationValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported external monitor orientation.");
        if (!updateSharedUiGeneralSettings({ { "externalMonitorOrientation", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"external_monitor_orientation\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_photo_timer") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_photo_timer requires value.");

        const std::string normalized = normalizePhotoTimerValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported photo timer value.");
        if (!updateSharedUiGeneralSettings({ { "photoTimer", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"photo_timer\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_photo_burst") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_photo_burst requires value.");

        const std::string normalized = normalizePhotoBurstValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported photo burst value.");
        if (!updateSharedUiGeneralSettings({ { "photoBurst", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"photo_burst\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_photo_format") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_photo_format requires value.");

        const std::string trimmed = trimAscii(*value);
        const std::string lower = toLowerAsciiCopy(trimmed);
        const bool supported = lower == "dng" || lower == "jpg" || lower == "jpeg" ||
                               lower == "png" || lower == "tif" || lower == "tiff" ||
                               lower == "dng+jpeg" || lower == "dng + jpeg" ||
                               lower == "dng_jpeg" || lower == "dng-jpeg" ||
                               lower == "dng+png" || lower == "dng + png" ||
                               lower == "dng_png" || lower == "dng-png" ||
                               lower == "dng+tif" || lower == "dng + tif" ||
                               lower == "dng_tif" || lower == "dng-tif" ||
                               lower == "dng+tiff" || lower == "dng + tiff" ||
                               lower == "dng_tiff" || lower == "dng-tiff";
        if (!supported)
            return errorReply(command.id, "Unsupported photo format value.");

        const std::string normalized = normalizePhotoFormatValue(*value);
        const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
        if (uiSettings.photoTimelapse != "Off" && !photoFormatIsTimelapseSafeValue(normalized))
            return errorReply(command.id, "Timelapse formats: DNG, JPEG, PNG or TIFF.");

        if (!updateSharedUiGeneralSettings({ { "photoFormat", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"photo_format\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_photo_timelapse") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_photo_timelapse requires value.");

        const std::string normalized = normalizePhotoTimelapseValue(*value);
        const auto requestedInterval = toLowerAsciiCopy(trimAscii(*value));
        if (normalized == "Off" && requestedInterval != "off" && requestedInterval != "none" && requestedInterval != "disabled")
            return errorReply(command.id, "Timelapse interval must be 0.1-86400 seconds (one decimal place) or Off.");
        const double intervalSeconds = photoTimelapseSecondsFromValue(normalized);
        const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
        const std::string selectedFormat = normalizePhotoFormatValue(
            command.string("format").value_or(uiSettings.photoFormat));

        if (intervalSeconds > 0 && !photoFormatIsTimelapseSafeValue(selectedFormat))
            return errorReply(command.id, "Timelapse formats: DNG, JPEG, PNG or TIFF.");

        if (intervalSeconds == 0) {
            camera_.stopTimelapse();
            if (!camera_.setStillExposureMode(camera_.settings().photoModeEnabled, uiSettings.photoLongExposureEnabled, 0))
                return errorReply(command.id, camera_.lastError());
            if (!updateSharedUiGeneralSettings({ { "photoTimelapse", "Off" } }))
                return errorReply(command.id, "Could not update shared UI settings.");
            return okReply(command.id, "\"photo_timelapse\":\"Off\",\"timelapse_active\":false," + settingsBody(camera_.settings()));
        }

        const CaptureSettings previous = camera_.settings();
        if (camera_.timelapseActive()) {
            if (!camera_.startTimelapse(photoCaptureFormatFromValue(selectedFormat), intervalSeconds))
                return errorReply(command.id, camera_.lastError());
        } else if (!camera_.setStillExposureMode(true, uiSettings.photoLongExposureEnabled, intervalSeconds))
            return errorReply(command.id, camera_.lastError());

        if (!updateSharedUiGeneralSettings({
                { "photoTimelapse", normalized },
                { "lastPhotoTimelapse", normalized },
                { "photoFormat", selectedFormat },
                { "photoModeEnabled", "true" },
                { "soundRecorderEnabled", "false" },
            })) {
            if (!camera_.timelapseActive()) camera_.applyCapturePreset(previous);
            return errorReply(command.id, "Could not update shared UI settings.");
        }

        return okReply(command.id,
                       "\"photo_timelapse\":\"" + escapeJson(normalized) +
                       "\",\"photo_format\":\"" + escapeJson(selectedFormat) +
                       "\",\"timelapse_active\":" + std::string(camera_.timelapseActive() ? "true" : "false") +
                       ",\"interval_seconds\":" +
                       std::to_string(intervalSeconds) + "," + settingsBody(camera_.settings()));
    }

    if (command.name == "set_ui_orientation") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_ui_orientation requires value.");

        const std::string normalized = normalizeUiOrientationValue(*value);
        if (!updateSharedUiGeneralSettings({ { "uiOrientation", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, settingsBody(camera_.settings()));
    }

    if (command.name == "set_camera_controls_opacity") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_camera_controls_opacity requires value.");

        const double clampedValue = std::clamp(*value, 0.15, 1.0);
        if (!updateSharedUiGeneralSettings({ { "cameraControlsOpacity", compactNumber(clampedValue) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, settingsBody(camera_.settings()));
    }

    if (command.name == "set_camera_controls_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_camera_controls_mode requires value.");

        const std::string normalized = normalizeCameraControlsModeValue(*value);
        if (!updateSharedUiGeneralSettings({ { "cameraControlsMode", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, settingsBody(camera_.settings()));
    }

    if (command.name == "audio_capabilities") {
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive())
            return errorReply(command.id, "Stop recording before checking audio capabilities.");
        const auto ui = readSharedUiSettings();
        const auto devices = detectAudioDevices();
        const auto selected = resolveAudioDeviceSelection(command.string("device").value_or(ui.audioInputDevice), devices.inputOptions, false);
        if (selected.empty()) return errorReply(command.id, "No audio input device detected.");
        std::string error;
        const auto modes = TimestampedAudioCapture::probe(audioDeviceIdFromSelectionValue(selected), &error);
        if (modes.empty()) return errorReply(command.id, error);
        std::ostringstream body;
        body << "\"device\":\"" << escapeJson(selected) << "\",\"modes\":[";
        for (size_t i = 0; i < modes.size(); ++i) {
            if (i) body << ',';
            body << "{\"format\":\"" << modes[i].format << "\",\"rate\":" << modes[i].rate
                 << ",\"channels\":" << modes[i].channels << '}';
        }
        body << ']';
        return okReply(command.id, body.str());
    }

    if (command.name == "set_audio_capture_options") {
        if (camera_.isRecording() || soundRecordingActive() || camera_.timelapseActive())
            return errorReply(command.id, "Stop recording before changing audio capture settings.");
        auto ui = readSharedUiSettings();
        if (const auto format = command.string("format")) {
            if (!validAudioFormat(*format)) return errorReply(command.id, "Invalid audio sample format.");
            ui.audioSampleFormat = *format;
        }
        if (const auto rate = command.number("rate")) {
            if (!std::isfinite(*rate) || *rate < 0 || *rate > 192000 || *rate != std::floor(*rate))
                return errorReply(command.id, "Invalid audio sample rate.");
            ui.audioSampleRate = int(*rate);
        }
        if (const auto channels = command.string("channels")) {
            unsigned first = 0, count = 0;
            if (!audioChannelRange(*channels, first, count)) return errorReply(command.id, "Invalid audio input channels.");
            ui.audioChannels = *channels;
        }
        if (!updateSharedUiGeneralSettings({{"audioSampleFormat", ui.audioSampleFormat},
                {"audioSampleRate", std::to_string(ui.audioSampleRate)}, {"audioChannels", ui.audioChannels}}))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"audio_options_saved\":true");
    }

    if (command.name == "set_audio_input_device") {
        if (camera_.isRecording() || soundRecordingActive())
            return errorReply(command.id, "Stop recording before changing audio input.");
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_audio_input_device requires value.");
        const AudioDeviceSnapshot audioDevices = detectAudioDevices();
        const std::string normalized = resolveAudioDeviceSelection(*value, audioDevices.inputOptions, false);
        if (!value->empty() && normalized.empty())
            return errorReply(command.id, "Selected audio input device is unavailable.");
        // A switch to another microphone turns Record Audio on.
        std::vector<std::pair<std::string, std::string>> audioUpdates = { { "audioInputDevice", normalized } };
        if (!audioDevices.inputOptions.empty() && normalized != readSharedUiSettings().audioInputDevice)
            audioUpdates.emplace_back("recordAudioEnabled", "true");
        if (!updateSharedUiGeneralSettings(audioUpdates))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"audio_input_device\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_audio_output_device") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_audio_output_device requires value.");
        const AudioDeviceSnapshot audioDevices = detectAudioDevices();
        const std::string normalized = resolveAudioDeviceSelection(*value, audioDevices.outputOptions, true);
        if (!normalizeAudioSelectionValue(*value, true).empty() && normalized.empty())
            return errorReply(command.id, "Selected audio output device is unavailable.");
        if (!updateSharedUiGeneralSettings({ { "audioOutputDevice", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"audio_output_device\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_input_volume") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_input_volume requires value.");
        const int clampedValue = static_cast<int>(std::clamp(std::llround(*value), 0ll, 100ll));
        if (!updateSharedUiGeneralSettings({ { "inputVolume", std::to_string(clampedValue) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"input_volume\":" + std::to_string(clampedValue));
    }

    if (command.name == "set_headphone_volume") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_headphone_volume requires value.");
        const int clampedValue = static_cast<int>(std::clamp(std::llround(*value), 0ll, 100ll));
        if (!updateSharedUiGeneralSettings({ { "headphoneVolume", std::to_string(clampedValue) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"headphone_volume\":" + std::to_string(clampedValue));
    }

    if (command.name == "set_battery_type") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_battery_type requires value.");

        const std::string normalizedType = normalizeBatteryTypeValue(*value);
        const SharedUiSettingsSnapshot currentUi = readSharedUiSettings();
        const std::string nextCapacity = normalizedBatteryCapacityForType(normalizedType, currentUi.batteryCapacity);
        const double fullVoltage = normalizedType == "Custom"
            ? currentUi.customBatteryFullVoltage
            : batteryDefaultFullVoltage(normalizedType);
        const double emptyVoltage = normalizedType == "Custom"
            ? currentUi.customBatteryEmptyVoltage
            : batteryDefaultEmptyVoltage(normalizedType);

        if (!updateSharedUiGeneralSettings({
                { "batteryType", normalizedType },
                { "batteryCapacity", nextCapacity },
                { "customBatteryFullVoltage", compactNumber(fullVoltage) },
                { "customBatteryEmptyVoltage", compactNumber(std::min(emptyVoltage, fullVoltage - 0.1)) },
            })) {
            return errorReply(command.id, "Could not update shared UI settings.");
        }

        return okReply(command.id,
                       "\"battery_type\":\"" + escapeJson(normalizedType) + "\""
                       + ",\"battery_capacity\":\"" + escapeJson(nextCapacity) + "\"");
    }

    if (command.name == "set_battery_capacity") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_battery_capacity requires value.");

        const SharedUiSettingsSnapshot currentUi = readSharedUiSettings();
        const std::string normalized = normalizedBatteryCapacityForType(currentUi.batteryType, *value);
        if (normalized != normalizeBatteryCapacityValue(*value))
            return errorReply(command.id, "Unsupported battery capacity value.");
        if (!updateSharedUiGeneralSettings({ { "batteryCapacity", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"battery_capacity\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "set_custom_battery_wh") {
        const auto value = command.number("value");
        if (!value)
            return errorReply(command.id, "set_custom_battery_wh requires value.");

        const int clampedValue = static_cast<int>(std::clamp(std::llround(*value), 10ll, 500ll));
        if (!updateSharedUiGeneralSettings({ { "customBatteryWh", std::to_string(clampedValue) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"custom_battery_wh\":" + std::to_string(clampedValue));
    }

    if (command.name == "set_custom_battery_voltage") {
        const SharedUiSettingsSnapshot currentUi = readSharedUiSettings();
        const auto full = command.number("full");
        const auto empty = command.number("empty");
        if (!full && !empty)
            return errorReply(command.id, "set_custom_battery_voltage requires full or empty.");

        double fullVoltage = full
            ? clampBatteryVoltageValue(*full, currentUi.customBatteryFullVoltage)
            : currentUi.customBatteryFullVoltage;
        double emptyVoltage = empty
            ? clampBatteryVoltageValue(*empty, currentUi.customBatteryEmptyVoltage)
            : currentUi.customBatteryEmptyVoltage;
        if (emptyVoltage >= fullVoltage)
            emptyVoltage = std::max(0.5, fullVoltage - 0.1);

        if (!updateSharedUiGeneralSettings({
                { "customBatteryFullVoltage", compactNumber(fullVoltage) },
                { "customBatteryEmptyVoltage", compactNumber(emptyVoltage) },
            })) {
            return errorReply(command.id, "Could not update shared UI settings.");
        }

        return okReply(command.id,
                       "\"custom_battery_full_voltage\":" + compactNumber(fullVoltage)
                       + ",\"custom_battery_empty_voltage\":" + compactNumber(emptyVoltage));
    }

    if (command.name == "set_sleep_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_sleep_mode requires value.");

        const std::string normalized = normalizeSleepModeValue(*value);
        if (trimAscii(*value) != normalized)
            return errorReply(command.id, "Unsupported sleep mode value.");
        if (!updateSharedUiGeneralSettings({ { "sleepMode", normalized } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"sleep_mode\":\"" + escapeJson(normalized) + "\"");
    }

    if (command.name == "get_mode_ladder")
        return okReply(command.id, "\"mode_ladder\":" + camera_.modeLadderJson());

    if (command.name == "set_mode_ladder") {
        // Dynamic resolution: any of modes (WIDTHxHEIGHT:BITS:hdr|sdr[:UPTO[:COMPRESSION[:LOG]]], comma-separated; the
        // last three fields are the operator's overrides, empty or auto = suggested; "resolutions" is the old name),
        // order (auto: the table's order; manual: the order of modes), enable_mode or disable_mode (one mode, enabled
        // with its fields on auto), enabled (true|false), aspects (the WebUI's aspect filter, comma-separated: 16:9,2.39:1; "" = All; alone it is
        // saved in a take too), tdn (keep, or off_in_4k: Dynamic resolution turns preview temporal denoise off for 4K
        // and crops and back on for 2K); dry_run=true only validates and returns the errors and warnings.
        const auto boolField = [&command](const char *name) -> std::optional<bool> {
            const auto value = command.string(name);
            if (!value)
                return std::nullopt;
            return *value == "true" || *value == "1";
        };
        const bool dryRun = boolField("dry_run").value_or(false);
        std::string json, error;
        const auto modes = command.string("modes") ? command.string("modes") : command.string("resolutions");
        if (!camera_.setModeLadder(modes, boolField("enabled"), command.string("enable_mode"), command.string("disable_mode"),
                                   command.string("aspects"), command.string("tdn"), command.string("order"), dryRun, &json, &error))
            return errorReply(command.id, error);
        return okReply(command.id, "\"mode_ladder\":" + json + (dryRun ? "" : "," + settingsBody(camera_.settings())));
    }

    if (command.name == "set_value_steps") {
        // T33: name=iso|shutter_angle|fps|wb, then any of values=v1,v2,... (empty = the built-in
        // list), free=true|false, increment=N; for shutter_angle also flicker_free=true|false and
        // mains_hz=50|60. Stored in UI.conf, which the touch UI watches.
        struct ListKeys {
            const char *name, *steps, *free, *increment;
            double low, high, incrementLow, incrementHigh;
        };
        static constexpr ListKeys lists[] = {
            {"iso", "isoSteps", "isoFree", "isoFreeIncrement", 50.0, 51200.0, 1.0, 10000.0},
            {"shutter_angle", "shutterAngleSteps", "shutterAngleFree", "shutterAngleFreeIncrement", 1.0, 360.0, 0.1, 180.0},
            {"fps", "fpsSteps", "fpsFree", "fpsFreeIncrement", 1.0, 280.0, 0.001, 100.0},
            {"wb", "wbSteps", "wbFree", "wbFreeIncrement", 1500.0, 12000.0, 10.0, 5000.0},
        };
        const auto name = command.string("name");
        const ListKeys *list = nullptr;
        for (const ListKeys &entry : lists) {
            if (name && *name == entry.name)
                list = &entry;
        }
        if (!list)
            return errorReply(command.id, "set_value_steps requires name=iso, shutter_angle, fps or wb.");
        std::vector<std::pair<std::string, std::string>> updates;
        if (const auto values = command.string("values")) {
            const std::vector<double> steps = parseValueStepsList(*values, list->low, list->high);
            if (!trimAscii(*values).empty() && steps.empty())
                return errorReply(command.id, "No usable values in that list.");
            std::vector<std::string> text;
            for (double value : steps)
                text.push_back(compactNumber(value));
            updates.emplace_back(list->steps, encodeSimpleListValue(text));
        }
        if (const auto free = command.string("free"))
            updates.emplace_back(list->free, parseUiSettingsBool(*free, false) ? "true" : "false");
        if (const auto increment = command.number("increment")) {
            if (!std::isfinite(*increment) || *increment < list->incrementLow || *increment > list->incrementHigh)
                return errorReply(command.id, "Increment out of range for that list.");
            updates.emplace_back(list->increment, compactNumber(*increment));
        }
        if (std::string(list->name) == "shutter_angle") {
            if (const auto flickerFree = command.string("flicker_free"))
                updates.emplace_back("flickerFreeShutterAngles", parseUiSettingsBool(*flickerFree, false) ? "true" : "false");
            if (const auto mains = command.number("mains_hz")) {
                if (*mains != 50.0 && *mains != 60.0)
                    return errorReply(command.id, "mains_hz must be 50 or 60.");
                updates.emplace_back("mainsHz", compactNumber(*mains));
            }
        }
        if (updates.empty())
            return errorReply(command.id, "set_value_steps needs values, free, increment, flicker_free or mains_hz.");
        if (!updateSharedUiGeneralSettings(updates))
            return errorReply(command.id, "Could not save the value list.");
        return okReply(command.id, valueStepsJson(readSharedUiSettings(), camera_.sensorName()));
    }

    if (command.name == "set_favorites_order") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_favorites_order requires value.");

        const std::vector<std::string> normalized = parseFavoritesOrderValue(*value);
        if (!updateSharedUiGeneralSettings({ { "favoritesOrder", encodeSimpleListValue(normalized) } }))
            return errorReply(command.id, "Could not update shared UI settings.");
        return okReply(command.id, "\"favorites_order\":" + jsonStringArray(normalized));
    }

    if (command.name == "apply_preset") {
        std::vector<std::pair<std::string, std::string>> uiUpdates;
        auto addBoolUpdate = [&](const char *key) -> bool {
            const auto value = command.string(key);
            if (!value)
                return true;
            uiUpdates.emplace_back(key, parseUiSettingsBool(*value, false) ? "true" : "false");
            return true;
        };
        auto addIntegerUpdate = [&](const char *key) -> bool {
            const auto value = command.string(key);
            if (!value)
                return true;
            const auto parsed = parseIntegerValue(*value);
            if (!parsed) {
                return false;
            }
            uiUpdates.emplace_back(key, std::to_string(*parsed));
            return true;
        };
        auto addDoubleUpdate = [&](const char *key) -> bool {
            const auto value = command.string(key);
            if (!value)
                return true;
            const auto parsed = parseDoubleValue(*value);
            if (!parsed) {
                return false;
            }
            uiUpdates.emplace_back(key, compactNumber(*parsed));
            return true;
        };
        auto addStringUpdate = [&](const char *key) {
            if (const auto value = command.string(key))
                uiUpdates.emplace_back(key, trimAscii(*value));
        };

        const std::string presetLabel =
            command.string("presetName").value_or(std::string("preset"));

        CaptureSettings presetSettings = camera_.settings();
        if (const auto value = command.string("cameraExposureMetering")) {
            const auto mode = normalizeExposureMetering(*value);
            if (mode.empty()) return errorReply(command.id, "Invalid preset metering mode.");
            presetSettings.exposureMetering = mode;
        }
        if (const auto value = command.string("cameraExposureCompensation")) {
            const auto ev = parseDoubleValue(*value);
            if (!ev || !std::isfinite(*ev) || *ev < -3.0 || *ev > 3.0)
                return errorReply(command.id, "Invalid preset exposure compensation.");
            presetSettings.exposureCompensation = std::round(*ev * 3.0) / 3.0;
        }
        // The secondary ignores the preset's photo keys completely (design 3.3): no presetSettings change, no UI update.
        const bool photoKeys = !secondaryRole();
        if (const auto value = command.string("photoModeEnabled"); value && photoKeys)
            presetSettings.photoModeEnabled = parseUiSettingsBool(*value, false);
        if (const auto value = command.string("photoLongExposureEnabled"); value && photoKeys)
            presetSettings.longExposureEnabled = parseUiSettingsBool(*value, false);
        if (photoKeys)
            addBoolUpdate("photoLongExposureEnabled");
        if (const auto value = command.string("photoBracketingEnabled"); value && photoKeys)
            presetSettings.bracketingEnabled = parseUiSettingsBool(*value, false);
        if (photoKeys && !addBoolUpdate("photoBracketingEnabled"))
            return errorReply(command.id, "Invalid preset bracketing toggle.");
        if (const auto value = command.string("photoBracketingEv"); value && photoKeys) {
            const auto ev = parseDoubleValue(*value);
            if (!ev || !std::isfinite(*ev) || *ev < 1.0 / 3.0 - 0.0001 || *ev > 3.0)
                return errorReply(command.id, "Invalid preset bracket EV offset.");
            presetSettings.bracketingEv = std::round(*ev * 3.0) / 3.0;
            uiUpdates.emplace_back("photoBracketingEv", compactNumber(presetSettings.bracketingEv));
        }
        if (const auto value = command.string("cameraRecordingFormat")) {
            const auto normalized = normalizeRecordingFormatValue(*value);
            if (normalized.empty()) return errorReply(command.id, "Invalid preset recording format.");
            presetSettings.recordingFormat = recordingFormatFromNormalizedValue(normalized);
        }
        if (const auto value = command.string("cameraTuningFile"))
            presetSettings.tuningFile = *value;
        if (const auto value = command.string("cameraProresColorProfile")) {
            if (!parseProresColorProfile(*value, presetSettings.proresColorProfile))
                return errorReply(command.id, "Invalid preset ProRes colour profile.");
        }
        if (const auto value = command.string("cameraCdngPreviewColorProfile")) {
            if (!parsePreviewColorProfile(*value, presetSettings.cdngPreviewColorProfile))
                return errorReply(command.id, "Invalid preset cDNG preview colour profile.");
        }
        if (const auto value = command.string("cameraProresProfile")) {
            if (*value != "hq" && *value != "422" && *value != "lt" && *value != "proxy")
                return errorReply(command.id, "Invalid preset ProRes profile.");
            presetSettings.proresProfile = *value == "hq" ? ProresProfile::HQ : *value == "lt"
                ? ProresProfile::LT : *value == "proxy" ? ProresProfile::Proxy : ProresProfile::Standard;
        }
        if (const auto value = command.string("cameraCdngCompression")) {
            if (*value == "lossy_3to1" || *value == "lossy_5to1") {
                presetSettings.recordingFormat = RecordingFormat::LossyDng;
                presetSettings.lossyDngRatio = *value == "lossy_5to1" ? LossyDngRatio::R5 : LossyDngRatio::R3;
                presetSettings.cdngCompression = CdngCompression::Uncompressed;
            } else {
                if (*value != "none" && *value != "lossless_jpeg")
                    return errorReply(command.id, "Invalid preset cDNG compression.");
                presetSettings.cdngCompression = *value == "lossless_jpeg"
                    ? CdngCompression::LosslessJpeg : CdngCompression::Uncompressed;
            }
        }
        if (const auto value = command.string("cameraCdngLog")) {
            if (!cdngLogFromString(*value, presetSettings.cdngLog))
                return errorReply(command.id, "Invalid preset Log.");
        }
        if (const auto value = command.string("cameraLossyDngRatio")) {
            if (*value != "3to1" && *value != "5to1")
                return errorReply(command.id, "Invalid preset lossy cDNG ratio.");
            presetSettings.lossyDngRatio = lossyDngRatioFromString(*value);
        }
        if (const auto value = command.string("cameraRawBitDepth")) {
            const auto bits = parseRawBitDepthValue(*value);
            if (bits != 8 && bits != 10 && bits != 12 && bits != 16)
                return errorReply(command.id, "Invalid preset bit depth.");
            presetSettings.rawBitDepth = bits;
        }
        if (const auto width = command.number("cameraResolutionWidth")) {
            const auto height = command.number("cameraResolutionHeight");
            if (!height || !std::isfinite(*width) || !std::isfinite(*height) ||
                *width < 2 || *height < 2 || *width > 16384 || *height > 16384)
                return errorReply(command.id, "Invalid preset resolution.");
            presetSettings.resolution = {uint32_t(*width), uint32_t(*height)};
        } else if (const auto value = command.string("cameraResolution")) {
            if (!parseResolutionText(*value, &presetSettings.resolution.width, &presetSettings.resolution.height))
                return errorReply(command.id, "Invalid preset resolution.");
        }
        if (const auto value = command.string("cameraH264Resolution")) {
            const auto text = toLowerAsciiCopy(trimAscii(*value));
            if (text == "match" || text == "match capture")
                presetSettings.h264Resolution = {0, 0};
            else if (!parseResolutionText(text, &presetSettings.h264Resolution.width, &presetSettings.h264Resolution.height))
                return errorReply(command.id, "Invalid preset processed-video resolution.");
        }
        if (const auto value = command.string("cameraFps")) {
            const auto fps = parseDoubleValue(*value);
            if (!fps || !std::isfinite(*fps) || *fps <= 0 || *fps > 280)
                return errorReply(command.id, "Invalid preset FPS.");
            presetSettings.fps = *fps;
        }
        if (const auto value = command.string("cameraIso")) {
            presetSettings.isoAuto = isAutoValue(*value);
            if (!presetSettings.isoAuto) {
                const auto iso = parseDoubleValue(*value);
                if (!iso || !std::isfinite(*iso) || *iso < 50 || *iso > 51200)
                    return errorReply(command.id, "Invalid preset ISO.");
                presetSettings.iso = uint32_t(std::llround(*iso));
            }
        }
        if (const auto value = command.string("cameraFpsSpeedRamp"))
            presetSettings.fpsSpeedRamp = parseUiSettingsBool(*value, presetSettings.fpsSpeedRamp);
        if (const auto value = command.string("cameraFpsSpeedRampShutter")) {
            if (*value != "angle" && *value != "exposure")
                return errorReply(command.id, "Invalid preset speed-ramp shutter.");
            presetSettings.fpsSpeedRampKeepExposure = *value == "exposure";
        }
        if (const auto value = command.string("cameraFpsSpeedRampAudio")) {
            if (*value != "real" && *value != "stretch")
                return errorReply(command.id, "Invalid preset speed-ramp audio.");
            presetSettings.fpsSpeedRampStretchAudio = *value == "stretch";
        }
        if (const auto value = command.string("cameraFpsSpeedRampAfter")) {
            if (*value != "stay" && *value != "return")
                return errorReply(command.id, "Invalid preset speed-ramp after-take option.");
            presetSettings.fpsSpeedRampReturn = *value == "return";
        }
        if (const auto value = command.string("cameraClipNameTemplate")) {
            const auto parsed = apertar::clipname::parse(*value);
            if (!parsed.ok)
                return errorReply(command.id, "Invalid preset clip name template: " + parsed.error);
            if (!secondaryRole() && cam1Client_.configured()) {
                const auto two = apertar::clipname::parseForTwoCameras(*value);
                if (!two.ok && two.error == std::string(apertar::clipname::kTwoCameraNameTooLong))
                    return errorReply(command.id, two.error);
            }
            presetSettings.clipNameTemplate = parsed.normalized;
        }
        if (const auto value = command.string("cameraFpsPhaseLock"))
            presetSettings.fpsPhaseLock = parseUiSettingsBool(*value, presetSettings.fpsPhaseLock);
        if (const auto value = command.string("cameraTimecodeMode")) {
            if (*value != "free_run" && *value != "rec_run")
                return errorReply(command.id, "Invalid preset timecode mode.");
            presetSettings.timecodeMode = *value == "rec_run" ? TimecodeMode::RecRun : TimecodeMode::FreeRun;
        }
        if (const auto value = command.number("cameraConformFps")) {
            if (!std::isfinite(*value) || *value < 1 || *value > 120)
                return errorReply(command.id, "Invalid preset conform FPS.");
            presetSettings.conformFps = *value;
        }
        if (const auto value = command.string("cameraClearHdr"))
            presetSettings.clearHdr = parseUiSettingsBool(*value, presetSettings.clearHdr);
        auto readHdrKnob = [&](const char *key, uint32_t &field, double maximum) -> bool {
            const auto value = command.number(key);
            if (!value)
                return true;
            if (!std::isfinite(*value) || *value < 0 || *value > maximum)
                return false;
            field = static_cast<uint32_t>(std::llround(*value));
            return true;
        };
        if (!readHdrKnob("cameraHdrThresholdHigh", presetSettings.hdrThresholdHigh, 4095) ||
            !readHdrKnob("cameraHdrThresholdLow", presetSettings.hdrThresholdLow, 4095) ||
            !readHdrKnob("cameraHdrBlend", presetSettings.hdrBlend, 7) ||
            !readHdrKnob("cameraHdrGainAdder", presetSettings.hdrGainAdder, 5))
            return errorReply(command.id, "Invalid preset Clear HDR setting.");
        if (presetSettings.hdrThresholdLow > presetSettings.hdrThresholdHigh)
            return errorReply(command.id, "Invalid preset Clear HDR thresholds: low is above high.");
        bool useSpeed = command.string("cameraShutterMode").value_or("") == "speed";
        auto shutter = useSpeed ? command.string("cameraShutterSpeed") : command.string("cameraShutterAngle");
        if (!shutter) {
            shutter = useSpeed ? command.string("cameraShutterAngle") : command.string("cameraShutterSpeed");
            useSpeed = !useSpeed;
        }
        if (shutter) {
            presetSettings.shutterAuto = isAutoValue(*shutter);
            if (!presetSettings.shutterAuto) {
                std::string value = trimAscii(*shutter);
                const bool seconds = useSpeed && !value.empty() && value.back() == 's';
                if (seconds) value.pop_back();
                if (useSpeed && value.rfind("1/", 0) == 0) value = value.substr(2);
                if (!useSpeed && value.size() >= 2 &&
                    static_cast<unsigned char>(value[value.size()-2]) == 0xC2 &&
                    static_cast<unsigned char>(value.back()) == 0xB0) value.resize(value.size()-2);
                const auto parsed = parseDoubleValue(value);
                if (!parsed || !std::isfinite(*parsed) || *parsed <= 0 || (!useSpeed && *parsed > 360))
                    return errorReply(command.id, "Invalid preset shutter.");
                const double microseconds = seconds ? 1000000.0 * *parsed : useSpeed ? 1000000.0 / *parsed
                    : *parsed / 360.0 * 1000000.0 / presetSettings.fps;
                if (microseconds > 30000000) return errorReply(command.id, "Invalid preset exposure time.");
                presetSettings.shutterUs = uint32_t(std::max(1ll, std::llround(microseconds)));
            }
        }
        if (const auto value = command.string("cameraWhiteBalance")) {
            presetSettings.whiteBalanceAuto = isAutoValue(*value);
            if (!presetSettings.whiteBalanceAuto) {
                auto text = trimAscii(*value);
                if (!text.empty() && (text.back() == 'K' || text.back() == 'k')) text.pop_back();
                const auto kelvin = parseDoubleValue(text);
                if (!kelvin || !std::isfinite(*kelvin) || *kelvin < 1500 || *kelvin > 12000)
                    return errorReply(command.id, "Invalid preset white balance.");
                presetSettings.whiteBalanceKelvin = uint32_t(std::llround(*kelvin));
            }
        }
        if (const auto value = command.string("cameraAutofocusMode"))
            presetSettings.autofocusMode = autofocusModeFromCommandValue(*value);
        if (const auto value = command.string("cameraAutofocusRange"))
            presetSettings.autofocusRange = autofocusRangeFromCommandValue(*value);
        if (const auto value = command.string("cameraAutofocusSpeed"))
            presetSettings.autofocusSpeed = autofocusSpeedFromCommandValue(*value);
        if (const auto x = command.number("cameraAutofocusWindowX")) {
            const auto y = command.number("cameraAutofocusWindowY");
            const auto w = command.number("cameraAutofocusWindowWidth");
            const auto h = command.number("cameraAutofocusWindowHeight");
            if (!y || !w || !h || !std::isfinite(*x) || !std::isfinite(*y) || !std::isfinite(*w) || !std::isfinite(*h) ||
                *x < 0 || *y < 0 || *w <= 0 || *h <= 0 || *x+*w > 1 || *y+*h > 1)
                return errorReply(command.id, "Invalid preset autofocus window.");
            presetSettings.autofocusWindowX = *x; presetSettings.autofocusWindowY = *y;
            presetSettings.autofocusWindowWidth = *w; presetSettings.autofocusWindowHeight = *h;
        }
        if (const auto value = command.string("timecodeMode")) {
            // The UI timecode. An older preset has only this one and sets the files' too.
            const auto normalized = normalizeTimecodeModeValue(*value);
            if (!command.string("cameraTimecodeMode"))
                presetSettings.timecodeMode = normalized == "Rec Run" ? TimecodeMode::RecRun : TimecodeMode::FreeRun;
            uiUpdates.emplace_back("timecodeMode", normalized);
        }

        if (!addBoolUpdate("zebraEnabled") ||
            !addDoubleUpdate("zebraThreshold") ||
            !addBoolUpdate("focusPeakingEnabled") ||
            !addDoubleUpdate("focusPeakingThreshold") ||
            !addBoolUpdate("grayscaleEnabled") ||
            !addBoolUpdate("smpteEnabled") ||
            !addBoolUpdate("anamorphicDesqueezeEnabled") ||
            !addBoolUpdate("falseColorEnabled") ||
            !addIntegerUpdate("falseColorMode") ||
            !addBoolUpdate("lutPreviewEnabled") ||
            !addBoolUpdate("horizontalLevelEnabled") ||
            !addBoolUpdate("guidesEnabled") ||
            !addIntegerUpdate("guidesThickness") ||
            !addBoolUpdate("centerMarkerEnabled") ||
            !addBoolUpdate("externalMonitorEnabled") ||
            !addBoolUpdate("photoModeEnabled") ||
            !addBoolUpdate("dateTimeOverlayEnabled") ||
            !addBoolUpdate("recordingFrameEnabled") ||
            !addBoolUpdate("frameBufferBarEnabled") ||
            !addBoolUpdate("recordingRedTimecodeEnabled") ||
            !addBoolUpdate("audioRecordedOutlineEnabled") ||
            !addBoolUpdate("fileTimecodeSeparate") ||
            !addBoolUpdate("soundRecorderEnabled") ||
            !addBoolUpdate("recordAudioEnabled") ||
            !addBoolUpdate("recordGyroEnabled") ||
            !addBoolUpdate("liveAudioMonitoringEnabled") ||
            !addBoolUpdate("audioMeterEnabled") ||
            !addDoubleUpdate("cameraControlsOpacity") ||
            !addIntegerUpdate("inputVolume") ||
            !addIntegerUpdate("audioSampleRate") ||
            !addIntegerUpdate("headphoneVolume") ||
            !addIntegerUpdate("customBatteryWh") ||
            !addDoubleUpdate("customBatteryFullVoltage") ||
            !addDoubleUpdate("customBatteryEmptyVoltage")) {
            return errorReply(command.id, "One of the preset numeric values is invalid.");
        }

        addStringUpdate("focusPeakingColor");
        addStringUpdate("lutPreviewFile");
        addStringUpdate("horizontalLevelColor");
        addStringUpdate("anamorphicRatio");
        addStringUpdate("guidesType");
        addStringUpdate("centerMarkerType");
        if (const auto uiOrientation = command.string("uiOrientation"))
            uiUpdates.emplace_back("uiOrientation", normalizeUiOrientationValue(*uiOrientation));
        if (const auto cameraControlsMode = command.string("cameraControlsMode"))
            uiUpdates.emplace_back("cameraControlsMode", normalizeCameraControlsModeValue(*cameraControlsMode));
        addStringUpdate("externalMonitorMode");
        addStringUpdate("recordCameras");
        addStringUpdate("externalMonitorInfoOverlay");
        if (const auto externalMonitorOrientation = command.string("externalMonitorOrientation")) {
            uiUpdates.emplace_back("externalMonitorOrientation",
                                   normalizeExternalMonitorOrientationValue(*externalMonitorOrientation));
        }
        addStringUpdate("photoTimer");
        addStringUpdate("photoBurst");
        if (const auto photoFormat = command.string("photoFormat")) {
            uiUpdates.emplace_back("photoFormat", normalizePhotoFormatValue(*photoFormat));
        }
        if (const auto photoTimelapse = command.string("photoTimelapse")) {
            uiUpdates.emplace_back("photoTimelapse", normalizePhotoTimelapseValue(*photoTimelapse));
        }
        presetSettings.timelapseExposureLimitUs = presetSettings.photoModeEnabled
            ? timelapseExposureLimitUs(photoTimelapseSecondsFromValue(command.string("photoTimelapse")
                .value_or(readSharedUiSettings().photoTimelapse))) : 0;
        addStringUpdate("audioInputDevice");
        addStringUpdate("audioOutputDevice");
        if (const auto format = command.string("audioSampleFormat"); format && !validAudioFormat(*format))
            return errorReply(command.id, "Invalid preset audio sample format.");
        if (const auto rate = command.number("audioSampleRate"); rate && (!std::isfinite(*rate) || *rate < 0 || *rate > 192000))
            return errorReply(command.id, "Invalid preset audio sample rate.");
        if (const auto channels = command.string("audioChannels")) {
            unsigned first = 0, count = 0;
            if (!audioChannelRange(*channels, first, count)) return errorReply(command.id, "Invalid preset audio input channels.");
        }
        addStringUpdate("audioSampleFormat");
        addStringUpdate("audioChannels");
        if (const auto batteryType = command.string("batteryType"))
            uiUpdates.emplace_back("batteryType", normalizeBatteryTypeValue(*batteryType));
        if (const auto batteryCapacity = command.string("batteryCapacity")) {
            const auto batteryType = command.string("batteryType");
            const std::string normalizedType = batteryType
                ? normalizeBatteryTypeValue(*batteryType)
                : readSharedUiSettings().batteryType;
            uiUpdates.emplace_back("batteryCapacity",
                                   normalizedBatteryCapacityForType(normalizedType, *batteryCapacity));
        }
        addStringUpdate("sleepMode");
        for (const char *key : {"monitoringOrder", "recordOrder", "audioOrder", "powerOrder", "systemOrder",
                               "wifiOrder", "infoOrder", "sidebarOrder", "favoritesOrder"})
            addStringUpdate(key);
        addStringUpdate("standbyTimeoutSeconds");
        addBoolUpdate("standbyUsbPowerOff");

        {
            // T34 (Q10): a preset that names a mode must be the one the ladder picks for its FPS; one
            // that names none follows the ladder.
            const bool namesMode = command.string("cameraRawBitDepth") || command.string("cameraClearHdr") ||
                                   command.number("cameraResolutionWidth") || command.string("cameraResolution");
            std::string ladderError;
            if (!camera_.applyLadderToPreset(presetSettings, namesMode, &ladderError))
                return errorReply(command.id, ladderError);
        }
        if (!camera_.applyCapturePreset(presetSettings, [&] {
                return uiUpdates.empty() || updateSharedUiGeneralSettings(uiUpdates);
            }))
            return errorReply(command.id, camera_.lastError());

        refreshLadderContext();
        return okReply(command.id,
                       "\"applied_preset\":\"" + escapeJson(trimAscii(presetLabel)) + "\""
                       + std::string(",\"state\":{") + settingsBody(camera_.settings()) + "}");
    }

    if (command.name == "apply_date_time") {
        const auto year = command.number("year");
        const auto month = command.number("month");
        const auto day = command.number("day");
        const auto hour = command.number("hour");
        const auto minute = command.number("minute");
        const auto timeZone = command.string("time_zone");
        if (!year || !month || !day || !hour || !minute || !timeZone || timeZone->empty())
            return errorReply(command.id, "apply_date_time requires year, month, day, hour, minute, and time_zone.");

        std::string errorMessage;
        if (!applyDateTimeSettings(static_cast<int>(*year),
                                   static_cast<int>(*month),
                                   static_cast<int>(*day),
                                   static_cast<int>(*hour),
                                   static_cast<int>(*minute),
                                   *timeZone,
                                   &errorMessage)) {
            return errorReply(command.id, errorMessage);
        }
        return okReply(command.id, "\"date_time_applied\":true");
    }

    if (command.name == "apply_time_zone") {
        const auto timeZone = command.string("time_zone");
        if (!timeZone || trimAscii(*timeZone).empty())
            return errorReply(command.id, "apply_time_zone requires time_zone.");

        bool networkTimeSynced = false;
        std::string errorMessage;
        if (!applyTimeZoneSettings(*timeZone, &networkTimeSynced, &errorMessage))
            return errorReply(command.id, errorMessage);

        return okReply(command.id,
                       "\"time_zone\":\"" + escapeJson(currentTimeZoneId()) + "\""
                       ",\"local_time_input\":\"" + escapeJson(currentLocalDateTimeInputValue()) + "\""
                       ",\"network_time_synced\":" + std::string(networkTimeSynced ? "true" : "false"));
    }

    if (command.name == "set_boot_config")
        return bootConfigSet(command);

    if (command.name == "set_fan_mode") {
        const auto value = command.string("value");
        if (!value)
            return errorReply(command.id, "set_fan_mode requires value.");

        std::string errorMessage;
        if (!applyFanMode(*value, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, "\"fan_mode\":\"" + escapeJson(*value) + "\"");
    }

    if (command.name == "storage_preroll") {
        std::optional<unsigned> seconds;
        if (const auto text = command.string("seconds")) {
            seconds = storagepreroll::parseSecondsArgument(*text);
            if (!seconds)
                return errorReply(command.id, "seconds must be a whole number from 1 to 10.");
        }
        const storagepreroll::GuardDecision decision = storagePrerollGuard(storagepreroll::Trigger::Manual);
        if (!decision.run) {
            storagepreroll::setPrerollLast("skipped: " + decision.reason);
            return errorReply(command.id, "Storage pre-roll cannot run now: " + decision.reason + ".");
        }
        requestStoragePreroll(storagepreroll::Trigger::Manual, seconds);
        return okReply(command.id, "\"storage_preroll_started\":true");
    }

    if (command.name == "format_media") {
        const std::string filesystemType = command.string("filesystem").value_or("exfat");
        std::string errorMessage;
        // The format asks for its own pre-roll when it is done; the watcher's mount change it causes is not an insert.
        struct FormatScope {
            std::atomic<bool> &running;
            std::atomic<int64_t> &doneMs;
            ~FormatScope() { doneMs.store(trimNowMs()); running.store(false); }
        } formatScope{storagePrerollFormatRunning_, storagePrerollFormatDoneMs_};
        storagePrerollFormatRunning_.store(true);
        if (!formatMediaAtPath(options_.mediaRoot, filesystemType, &errorMessage))
            return errorReply(command.id, errorMessage);
        requestStoragePreroll(storagepreroll::Trigger::Format, std::nullopt);
        return okReply(command.id,
                       "\"media_formatted\":true,\"filesystem\":\""
                           + escapeJson(formatFilesystemDisplayName(filesystemType)) + "\"");
    }

    if (command.name == "eject_media") {
        std::string errorMessage;
        if (!ejectMediaAtPath(options_.mediaRoot, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, "\"media_ejected\":true");
    }

    if (command.name == "mount_media") {
        const auto devicePath = command.string("device_path");
        if (!devicePath || trimAscii(*devicePath).empty())
            return errorReply(command.id, "mount_media requires device_path.");

        std::string errorMessage;
        if (!mountMediaDeviceAtPath(*devicePath, options_.mediaRoot, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id,
                       "\"media_mounted\":true,\"device_path\":\"" + escapeJson(trimAscii(*devicePath)) + "\"");
    }

    if (command.name == "get_media_test_state") {
        std::lock_guard lock(mediaSpeedMutex_);
        return okReply(command.id, std::string("\"running\":") + (mediaSpeedTestRunning_ ? "true" : "false") +
            ",\"mbps\":" + jsonNumber(mediaSpeedLastWriteSpeedMBps_, 2) +
            ",\"bytes\":" + std::to_string(mediaSpeedTestRunning_ ? mediaSpeedCurrentBytes_ : mediaSpeedLastBytes_) +
            ",\"used_fio\":" + ((mediaSpeedTestRunning_ ? mediaSpeedCurrentUsedFio_ : mediaSpeedLastUsedFio_) ? "true" : "false") +
            ",\"error\":\"" + escapeJson(mediaSpeedError_) + "\"");
    }
    if (command.name == "start_sd_backup") {
        // compress: "true" (default) or "false" (keep the shrunk .img)
        const auto compressText = command.string("compress");
        const bool compress = !compressText || (*compressText != "false" && *compressText != "0");
        std::string errorMessage;
        if (!startSdBackup(compress, &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, "\"sd_backup_started\":true");
    }
    if (command.name == "cancel_sd_backup") {
        cancelSdBackup();
        return okReply(command.id, "\"sd_backup_cancelled\":true");
    }
    if (command.name == "run_media_speed_test") {
        std::string errorMessage;
        if (!startMediaSpeedTest(&errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, "\"media_speed_test_started\":true");
    }

    if (command.name == "record_start") {
        const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
        const AudioDeviceSnapshot audioDevices = detectAudioDevices();
        AudioRecordingOptions audioOptions = audioRecordingOptionsFromUiSettings(uiSettings, audioDevices);
        auto boolField = [](const std::optional<std::string> &value, bool fallback) {
            if (!value)
                return fallback;
            return *value == "true" || *value == "1";
        };
        const bool soundOnly = !secondaryRole() && boolField(command.string("sound_only"), uiSettings.soundRecorderEnabled);
        GyroRecordingOptions gyroOptions;
        gyroOptions.enabled = soundOnly ? false : uiSettings.recordGyroEnabled;
        if (const auto gyroEnabled = command.string("gyro_enabled")) {
            gyroOptions.enabled = soundOnly ? false : (*gyroEnabled == "true" || *gyroEnabled == "1");
        }
        if (const auto audioEnabled = command.string("audio_enabled")) {
            audioOptions.enabled = (*audioEnabled == "true" || *audioEnabled == "1");
        }
        if (secondaryRole()) {   // no audio, gyro or sound-only on the secondary (design 3.3)
            audioOptions.enabled = false;
            gyroOptions.enabled = false;
        }
        if (const auto monitoringEnabled = command.string("audio_monitoring_enabled")) {
            audioOptions.liveMonitoringEnabled = (*monitoringEnabled == "true" || *monitoringEnabled == "1");
        }
        if (const auto inputVolume = command.number("audio_input_volume")) {
            const auto clamped = std::clamp(*inputVolume, 0.0, 100.0);
            audioOptions.inputVolume = static_cast<uint8_t>(std::lround(clamped));
        }
        if (const auto outputVolume = command.number("audio_output_volume")) {
            const auto clamped = std::clamp(*outputVolume, 0.0, 100.0);
            audioOptions.outputVolume = static_cast<uint8_t>(std::lround(clamped));
        }
        if (const auto inputDevice = command.string("audio_input_device"); inputDevice && !inputDevice->empty()) {
            const std::string resolvedSelection =
                resolveAudioDeviceSelection(*inputDevice, audioDevices.inputOptions, false);
            const std::string recorderDevice =
                audioDeviceIdFromSelectionValue(resolvedSelection.empty() ? *inputDevice : resolvedSelection);
            if (audioOptions.enabled && recorderDevice.empty())
                return errorReply(command.id, "Selected audio input device is unavailable.");
            audioOptions.inputDevice = recorderDevice;
        }
        if (const auto outputDevice = command.string("audio_output_device"); outputDevice && !outputDevice->empty()) {
            const std::string resolvedSelection =
                resolveAudioDeviceSelection(*outputDevice, audioDevices.outputOptions, true);
            const std::string recorderDevice =
                audioDeviceIdFromSelectionValue(resolvedSelection.empty() ? *outputDevice : resolvedSelection);
            if (!recorderDevice.empty())
                audioOptions.outputDevice = recorderDevice;
            else
                audioOptions.liveMonitoringEnabled = false;
        }

        if (soundOnly) {
            audioOptions.enabled = true;
            if (audioOptions.inputDevice.empty() && !audioDevices.inputOptions.empty())
                audioOptions.inputDevice = audioDeviceIdFromSelectionValue(audioDevices.inputOptions.front().id);
        }

        if (audioOptions.inputDevice.empty())
            audioOptions.enabled = false;
        if (!audioOptions.enabled) {
            audioOptions.liveMonitoringEnabled = false;
            audioOptions.outputDevice.clear();
        } else if (audioOptions.outputDevice.empty() || audioOptions.outputVolume == 0) {
            audioOptions.liveMonitoringEnabled = false;
            audioOptions.outputDevice.clear();
        }

        if (soundOnly) {
            if (!audioOptions.enabled)
                return errorReply(command.id, "Sound Recorder requires an audio input device.");

            controlServer_.broadcast("{\"event\":\"prepare_recording\"}");
            std::this_thread::sleep_for(std::chrono::milliseconds(220));

            std::string errorMessage;
            if (!startSoundRecording(audioOptions, &errorMessage))
                return errorReply(command.id, errorMessage);
            return okReply(command.id, "\"recording\":true,\"sound_recording\":true");
        }

        if (soundRecordingActive())
            return errorReply(command.id, "Stop Sound Recorder before starting camera recording.");

        // The optional fields of a take on a slot (design 6.2): start_us, stop_us, clip_name, tc_offset_us. None given =
        // a take exactly as before. Refused before anything starts (and before the audio sleep).
        CameraController::TakeOptions takeOptions;
        {
            bool present = false;
            if (!wholeNumberField(command, "start_us", &takeOptions.startUs, &present) || (present && takeOptions.startUs <= 0))
                return errorReply(command.id, "start_us must be a number.");
            if (!wholeNumberField(command, "stop_us", &takeOptions.stopUs, &present) || (present && takeOptions.stopUs <= 0))
                return errorReply(command.id, "stop_us must be a number.");
            if (!wholeNumberField(command, "tc_offset_us", &takeOptions.tcOffsetUs, &takeOptions.hasTcOffset))
                return errorReply(command.id, "tc_offset_us must be a number.");
            if (const auto clipName = command.string("clip_name")) {
                if (!clipname::validVerbatimName(*clipName))
                    return errorReply(command.id, clipname::kInvalidClipName);
                takeOptions.clipName = *clipName;
            } else if (command.fields.count("clip_name")) {
                return errorReply(command.id, clipname::kInvalidClipName);
            }
        }
        // Cam1 configured (design 6.1, 6.2): which cameras roll, one clip number for both names, and with cam1 in the take
        // the slot, the published take and cam1's record_start, sent before the audio sleep and cam0's start. The {cam}
        // rule applies to every name (ClipName.hpp ensureCamToken). With no cam1 none of this runs.
        Cam1TakeStart cam1Take;
        struct StartingGuard {
            std::atomic<bool> &flag;
            ~StartingGuard() { flag.store(false, std::memory_order_release); }
        } startingGuard{primaryTakeStarting_};
        if (!secondaryRole() && cam1Client_.configured()) {
            primaryTakeStarting_.store(true, std::memory_order_release);
            takeOptions.twoCameras = true;
            cam1Take = prepareCam1Take(command, TakeViews{uiSettings.recordCameras, uiSettings.previewSource, uiSettings.hdmi1Source},
                                       takeOptions);
            if (cam1Take.refused)
                return errorReply(command.id, cam1Take.refusal);
            if (cam1Take.cameras == takeplan::kCam1)
                return startCam1OnlyTake(command, cam1Take);
        }

        if (audioOptions.enabled) {
            controlServer_.broadcast("{\"event\":\"prepare_recording\"}");
            std::this_thread::sleep_for(std::chrono::milliseconds(220));
        }

        if (!camera_.startRecording(audioOptions, gyroOptions, takeOptions)) {
            if (cam1Take.reply)   // cam1 was told: it stops what it started, at once (design 4.6)
                cam1Client_.abandonTake(cam1Take.cam1StartUs);
            return errorReply(command.id, camera_.lastError());
        }
        if (!secondaryRole() && cam1Client_.configured() && !cam1Take.reply)
            cam1Client_.noteTake();   // a take without cam1: this process has had a take (design 4.6 rule 3)
        syncRecordingTracking(true);
        return okReply(command.id, std::string("\"recording\":true,\"recording_has_dropped_frames\":")
                       + (camera_.recordingHasDroppedFrames() ? "true" : "false")
                       + ",\"recording_dropped_frames\":" + std::to_string(camera_.recordingDroppedFrames()));
    }

    if (command.name == "capture_photo") {
        const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
        const std::string selectedFormat = command.string("format").value_or(uiSettings.photoFormat);
        const auto requestedCount = command.number("count");
        if (command.fields.count("count") && (!requestedCount || !std::isfinite(*requestedCount) ||
            *requestedCount < 1 || *requestedCount > 10 || std::floor(*requestedCount) != *requestedCount))
            return errorReply(command.id, "Photo burst count must be a whole number between 1 and 10.");
        const auto captureSettings = camera_.settings();
        const unsigned count = usesStillBracketing(captureSettings)
            ? 3 : requestedCount ? static_cast<unsigned>(*requestedCount) : 1;
        if (!camera_.capturePhoto(photoCaptureFormatFromValue(selectedFormat), count))
            return errorReply(command.id, camera_.lastError());

        if (count == 1) {
            const std::string event = "{\"event\":\"photo_capture\"}";
            handleTriggerEvent(event);
            controlServer_.broadcast(event);
        }
        const auto mediaWrite = camera_.mediaWriteStatus();
        return okReply(command.id, "\"photo_capture\":true,\"photo_count\":" + std::to_string(count) +
                       ",\"media_writes_pending\":" + (mediaWrite.pending ? "true" : "false") +
                       ",\"media_write_revision\":" + std::to_string(mediaWrite.revision));
    }

    if (command.name == "timelapse_start") {
        const SharedUiSettingsSnapshot uiSettings = readSharedUiSettings();
        const std::string normalized = normalizePhotoTimelapseValue(
            command.string("value").value_or(uiSettings.photoTimelapse));
        const double intervalSeconds = photoTimelapseSecondsFromValue(normalized);
        if (intervalSeconds == 0)
            return errorReply(command.id, "Enable a timelapse interval first.");

        const std::string selectedFormat = normalizePhotoFormatValue(
            command.string("format").value_or(uiSettings.photoFormat));
        if (!photoFormatIsTimelapseSafeValue(selectedFormat))
            return errorReply(command.id, "Timelapse formats: DNG, JPEG, PNG or TIFF.");

        if (!camera_.timelapseActive() &&
            !camera_.setStillExposureMode(true, uiSettings.photoLongExposureEnabled, intervalSeconds))
            return errorReply(command.id, camera_.lastError());
        if (!camera_.startTimelapse(photoCaptureFormatFromValue(selectedFormat), intervalSeconds))
            return errorReply(command.id, camera_.lastError());

        if (!updateSharedUiGeneralSettings({
                { "photoModeEnabled", "true" },
                { "photoTimelapse", normalized },
                { "photoFormat", selectedFormat },
                { "soundRecorderEnabled", "false" },
            })) {
            camera_.stopTimelapse();
            return errorReply(command.id, "Could not update shared UI settings.");
        }

        return okReply(command.id,
                       "\"timelapse_active\":true,\"photo_timelapse\":\"" + escapeJson(normalized) +
                       "\",\"photo_format\":\"" + escapeJson(selectedFormat) +
                       "\",\"interval_seconds\":" + std::to_string(intervalSeconds));
    }

    if (command.name == "timelapse_stop") {
        camera_.stopTimelapse();
        const auto mediaWrite = camera_.mediaWriteStatus();
        return okReply(command.id, std::string("\"timelapse_active\":false,\"media_writes_pending\":") +
                       (mediaWrite.pending ? "true" : "false") +
                       ",\"media_write_revision\":" + std::to_string(mediaWrite.revision));
    }

    if (command.name == "record_stop") {
        if (storagepreroll::prerollActive()) {   // a pre-roll ends early (its clip is still deleted)
            storagePrerollStop_.store(true);
            return okReply(command.id, "\"recording\":false,\"storage_preroll_stopped\":true");
        }
        if (soundRecordingActive()) {
            stopSoundRecording();
            return okReply(command.id, "\"recording\":false,\"sound_recording\":false");
        }

        // stop_us (design 6.2): the take ends on that slot. The buffer safety stop arrives here as a plain record_stop,
        // so safetyStopState().active tells it apart: it stops at once, with no wait, whatever a stop_us says. (Cam1's
        // next-slot stop_us for it is the relay's, T64: takeslots::stopUsFor(now, 0, rate).)
        int64_t stopUs = 0;
        bool stopPresent = false;
        if (!wholeNumberField(command, "stop_us", &stopUs, &stopPresent) || (stopPresent && stopUs <= 0))
            return errorReply(command.id, "stop_us must be a number.");
        const bool safetyStop = bufferbudget::safetyStopState().active.load(std::memory_order_acquire);
        if (safetyStop)
            stopUs = 0;
        // cam1 in the take (design 6.2 Stop): its record_stop goes first, ahead of the relay's FIFO, and the press waits
        // until the line is written, bounded at the stop lead minus 2T; cam0 then stops on the same slot. A safety stop
        // stops cam0 at once and gives cam1 the next slot, with no wait. With the link down cam1's stop is kept.
        const bool cam1Configured = !secondaryRole() && cam1Client_.configured();
        if (cam1Configured && (cam1OnlyTakeActive() || !cam1Client_.takeClip().empty())) {
            const CaptureSettings settings = camera_.settings();
            const takeslots::Rate rate0 = takeRateOf(settings.fps);
            const takeslots::Rate rate1 =
                takeRateOf(jsonkeys::numberOf(cam1Client_.snapshot().settings, "fps").value_or(settings.fps));
            const int64_t nowUs = takeClockUs(CLOCK_BOOTTIME);
            const int64_t periodUs = takePeriodUs(rate0);
            const int64_t slotStopUs =
                stopPresent ? stopUs : takeslots::stopUsFor(nowUs, safetyStop ? 0 : takeplan::stopLeadUs(periodUs), rate0);
            const ControlClient::StopOutcome outcome =
                cam1Client_.stopTake(onCam1Grid(slotStopUs, rate0, rate1), safetyStop ? 0 : takeplan::stopWaitMs(periodUs));
            if (outcome.pending)
                std::cerr << "ApertarCore cam1's stop kept for the relink\n";
            if (cam1OnlyTakeActive()) {
                // The take state ends at cam1's reply or its `recording` event (onCam1TakeChange), or now when no reply
                // will come: the stop is pending, or cam1 was no longer in the take.
                if (!outcome.inTake || outcome.pending)
                    endCam1OnlyTake();
                return okReply(command.id, "\"recording\":false,\"recording_has_dropped_frames\":false,\"recording_dropped_frames\":0");
            }
            if (!safetyStop)
                stopUs = slotStopUs;
        }
        if (cam1Configured && !camera_.isRecording() && !camera_.rawTakeActive()) {
            cam1Client_.takeFinished();   // cam0's side already ended (a failure stop); cam1's stop went above
            syncRecordingTracking(false);
            return okReply(command.id, "\"recording\":false,\"recording_has_dropped_frames\":false,\"recording_dropped_frames\":0");
        }
        if (!camera_.stopRecording(stopUs))
            return errorReply(command.id, camera_.lastError());
        if (cam1Configured)
            cam1Client_.takeFinished();   // the `refused` hold and a settled `lost` end with the take
        syncRecordingTracking(false);
        return okReply(command.id, std::string("\"recording\":false,\"recording_has_dropped_frames\":")
                       + (camera_.recordingHasDroppedFrames() ? "true" : "false")
                       + ",\"recording_dropped_frames\":" + std::to_string(camera_.recordingDroppedFrames()));
    }

    if (command.name == "preview_subscribe") {
        enqueueCurrentPreviewRegistrations();
        return okReply(command.id, "\"preview_subscribed\":true");
    }

    if (command.name == "restart_system") {
        std::string errorMessage;
        if (!invokeSystemPowerAction("reboot", &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, "\"restarting\":true");
    }

    if (command.name == "power_off_system") {
        std::string errorMessage;
        if (!invokeSystemPowerAction("poweroff", &errorMessage))
            return errorReply(command.id, errorMessage);
        return okReply(command.id, "\"powering_off\":true");
    }

    if (command.name == "shutdown") {
        requestShutdown();
        return okReply(command.id, "\"shutting_down\":true");
    }

    return errorReply(command.id, "Unknown command: " + command.name);
}

void ApertarCoreApp::publishEvent(const std::string &eventJson)
{
    handleTriggerEvent(eventJson);
    noteRelayEvent(eventJson);

    // Settings must also reach the separate HDMI process immediately, not just
    // the command's requester. These events cannot be collected into its reply.
    if (eventJson.find("\"event\":\"settings\"") != std::string::npos ||
        eventJson.find("\"event\":\"recording_health\"") != std::string::npos ||
        eventJson.find("\"event\":\"recording\"") != std::string::npos ||
        eventJson.find("\"event\":\"media\"") != std::string::npos ||
        eventJson.find("\"event\":\"standby\"") != std::string::npos ||
        eventJson.find("\"event\":\"still_exposure\"") != std::string::npos ||
        eventJson.find("\"event\":\"media_write_state\"") != std::string::npos ||
        eventJson.find("\"event\":\"buffer\"") != std::string::npos ||
        eventJson.find("\"event\":\"controls\"") != std::string::npos ||
        eventJson.find("\"event\":\"photo_write_error\"") != std::string::npos ||
        eventJson.find("\"event\":\"timelapse_progress\"") != std::string::npos ||
        eventJson.find("\"action\":\"standby_power_wake\"") != std::string::npos ||
        eventJson.find("\"action\":\"standby_power_sleep\"") != std::string::npos ||
        eventJson.find("\"action\":\"power_button_press\"") != std::string::npos) {
        controlServer_.broadcast(eventJson);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        if (collectingCommandEvents_) {
            pendingCommandEvents_.push_back(eventJson);
            return;
        }
    }

    controlServer_.broadcast(eventJson);
}

void ApertarCoreApp::handleTriggerEvent(const std::string &eventJson)
{
    if (eventJson.find("\"event\":\"still_exposure\"") != std::string::npos) {
        recordingIndicatorOutput_.setStillExposureActive(
            eventJson.find("\"still_exposure_active\":true") != std::string::npos);
        return;
    }

    if (eventJson.find("\"event\":\"recording\"") != std::string::npos) {
        if (eventJson.find("\"active\":true") != std::string::npos) {
            recordingIndicatorOutput_.setRecordingActive(true);
            if (eventJson.find("\"adopted\":true") == std::string::npos)   // an adopted take sends no pulse (design 4.6)
                triggerOutput_.pulse(TriggerOutput::Event::RecordingStart);
            return;
        }
        if (eventJson.find("\"active\":false") != std::string::npos)
            recordingIndicatorOutput_.setRecordingActive(false);
        return;
    }

    if (eventJson.find("\"event\":\"photo_capture\"") != std::string::npos) {
        recordingIndicatorOutput_.pulseCapture();
        triggerOutput_.pulse(TriggerOutput::Event::Still);
        return;
    }

    if (eventJson.find("\"event\":\"timelapse_frame\"") != std::string::npos) {
        recordingIndicatorOutput_.pulseCapture();
        triggerOutput_.pulse(TriggerOutput::Event::TimelapseFrame);
        return;
    }

    if (eventJson.find("\"event\":\"timelapse\"") != std::string::npos &&
        eventJson.find("\"active\":true") != std::string::npos) {
        triggerOutput_.pulse(TriggerOutput::Event::TimelapseStart);
    }
}

void ApertarCoreApp::publishPreviewFrame(const PreviewFrameDescriptor &frame)
{
    if (!frame.registration && !secondaryRole())
        noteRelayFrame(static_cast<int64_t>(frame.timestampUs));   // the live sync check pairs these with cam1's (design 7.6)
    std::vector<int> attachedFds;
    if (frame.registration) {
        const int layoutPlaneCount = std::max(0, std::min(frame.planeCount, 3));
        for (int i = 0; i < layoutPlaneCount; ++i) {
            if (frame.planeFds[i] >= 0)
                attachedFds.push_back(frame.planeFds[i]);
        }
        if (attachedFds.empty() && frame.fd >= 0)
            attachedFds.push_back(frame.fd);
        if (attachedFds.empty())
            return;
    }

    std::ostringstream out;
    out << "{\"event\":\"" << (frame.registration ? "preview_buffer" : "preview_frame") << "\""
        << ",\"slot\":" << frame.slotIndex
        << ",\"frame_id\":" << frame.frameId
        << ",\"timestamp_us\":" << frame.timestampUs;

    const int planeCount = std::max(0, std::min(frame.planeCount, 3));
    if (frame.registration) {
        out << ",\"width\":" << frame.width
            << ",\"height\":" << frame.height
            << ",\"stride\":" << frame.stride
            << ",\"capture_width\":" << frame.captureWidth
            << ",\"capture_height\":" << frame.captureHeight
            << ",\"size\":" << frame.size
            << ",\"fourcc\":\"" << escapeJson(frame.fourcc) << "\"";

        if (planeCount > 0) {
            const int attachedPlaneCount = std::max(1, static_cast<int>(attachedFds.size()));
            out << ",\"plane_count\":" << attachedPlaneCount
                << ",\"layout_plane_count\":" << planeCount;
            for (int i = 0; i < planeCount; ++i) {
                out << ",\"plane" << i << "_offset\":" << frame.planeOffsets[i]
                    << ",\"plane" << i << "_pitch\":" << frame.planePitches[i]
                    << ",\"plane" << i << "_length\":" << frame.planeLengths[i];
            }
        } else {
            out << ",\"plane_count\":1";
        }

        out << ",\"fd_attached\":true";
    }
    out << "}";

    if (frame.registration) {
        controlServer_.broadcastWithFds(out.str(), attachedFds);
    } else {
        controlServer_.broadcast(out.str());
    }
}

void ApertarCoreApp::runPreviewPublisher()
{
    std::unique_lock<std::mutex> lock(previewMutex_);
    while (true) {
        previewCv_.wait(lock, [this]() {
            return !previewPublisherRunning_ ||
                   !pendingPreviewRegistrations_.empty() ||
                   pendingPreviewFrame_.has_value();
        });

        if (!previewPublisherRunning_ &&
            pendingPreviewRegistrations_.empty() &&
            !pendingPreviewFrame_)
            break;

        PreviewFrameDescriptor frame;
        if (!pendingPreviewRegistrations_.empty()) {
            frame = std::move(pendingPreviewRegistrations_.front());
            pendingPreviewRegistrations_.pop_front();
        } else if (pendingPreviewFrame_) {
            frame = std::move(*pendingPreviewFrame_);
            pendingPreviewFrame_.reset();
        } else {
            continue;
        }
        lock.unlock();
        publishPreviewFrame(frame);
        closeOwnedPreviewFrame(&frame);
        lock.lock();
    }

    while (!pendingPreviewRegistrations_.empty()) {
        closeOwnedPreviewFrame(&pendingPreviewRegistrations_.front());
        pendingPreviewRegistrations_.pop_front();
    }
    if (pendingPreviewFrame_) {
        closeOwnedPreviewFrame(&*pendingPreviewFrame_);
        pendingPreviewFrame_.reset();
    }
    lastPreviewFrame_.reset();
}

void ApertarCoreApp::stopPreviewPublisher()
{
    {
        std::lock_guard<std::mutex> lock(previewMutex_);
        previewPublisherRunning_ = false;
    }
    previewCv_.notify_all();

    if (previewThread_.joinable())
        previewThread_.join();

    std::lock_guard<std::mutex> lock(previewMutex_);
    while (!pendingPreviewRegistrations_.empty()) {
        closeOwnedPreviewFrame(&pendingPreviewRegistrations_.front());
        pendingPreviewRegistrations_.pop_front();
    }
    if (pendingPreviewFrame_) {
        closeOwnedPreviewFrame(&*pendingPreviewFrame_);
        pendingPreviewFrame_.reset();
    }
    lastPreviewFrame_.reset();
    for (auto &[slotIndex, frame] : registeredPreviewFrames_) {
        (void)slotIndex;
        closeOwnedPreviewFrame(&frame);
    }
    registeredPreviewFrames_.clear();
}

void ApertarCoreApp::requestShutdown()
{
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        shutdownRequested_ = true;
    }
    waitCv_.notify_all();
}

} // namespace apertar
