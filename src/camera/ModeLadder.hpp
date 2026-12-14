// Dynamic resolution (the mode ladder): pure logic, no libcamera, so it compiles and is tested on any host.
// CameraController owns the sanitiser, so it supplies each mode's state (valid, usable,
// ceiling) as plain numbers; this file parses, validates, orders, chooses and prints.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace apertar::ladder {

// The recording formats a step can name (field 5 of its text). The four first are the raw compressions of cDNG
// (none, lossless_jpeg) and Lossy DNG (lossy_3to1, lossy_5to1); the order is the order of the ceilings.
inline constexpr size_t kFormatCount = 10;
inline constexpr const char *kFormatWords[kFormatCount] = { "none", "lossless_jpeg", "lossy_3to1", "lossy_5to1", "mlv",
                                                           "prores_hq", "prores", "prores_lt", "prores_proxy", "h264" };

inline bool isFormatWord(const std::string &word)
{
    return std::any_of(std::begin(kFormatWords), std::end(kFormatWords), [&](const char *w) { return word == w; });
}

// A raw compression word: the formats the limits table has rows for.
inline bool isRawCompressionWord(const std::string &word)
{
    return word == "none" || word == "lossless_jpeg" || word == "lossy_3to1" || word == "lossy_5to1";
}

// The format words ProRes and H.264 use: processed formats, 10-bit sensor modes only.
inline bool isProcessedFormatWord(const std::string &word)
{
    return word.rfind("prores", 0) == 0 || word == "h264";
}

inline std::string formatLabel(const std::string &word)
{
    if (word == "none") return "cDNG Uncompressed";
    if (word == "lossless_jpeg") return "cDNG Lossless";
    if (word == "lossy_3to1") return "Lossy DNG 3:1";
    if (word == "lossy_5to1") return "Lossy DNG 5:1";
    if (word == "mlv") return "MLV";
    if (word == "prores_hq") return "ProRes 422 HQ";
    if (word == "prores") return "ProRes 422";
    if (word == "prores_lt") return "ProRes 422 LT";
    if (word == "prores_proxy") return "ProRes 422 Proxy";
    if (word == "h264") return "H.264";
    return word;
}

struct Rung {
    uint32_t width = 3840;
    uint32_t height = 2160;
    uint32_t bits = 12;       // 10, 12 or 16
    bool clearHdr = false;
    // The raw format the table gives this mode: "none" (uncompressed cDNG), "lossless_jpeg", or empty = the default:
    // Clear HDR uncompressed, SDR lossless. Set by CameraController from the table's cell; never saved or parsed.
    std::string compression;
    // The operator's overrides of the suggestion (saved with the mode, fields 4-6 of its text). Empty or 0 or -1 =
    // auto: the table decides.
    double upTo = 0.0;            // the fps this step serves up to; 0 = the table's cap
    std::string formatSet;        // one of kFormatWords; empty = the Record format (cDNG and Lossy DNG: the table's compression)
    int log = -1;                 // CineMate Log when this step is applied: 1 on, 0 off, -1 = leave the camera's
};

// The raw compression of this mode: the step's own when it names one, else the table's, else the default for its
// class. The table's compression is what an auto step uses when the Record format is cDNG.
inline std::string effectiveCompression(const Rung &r)
{
    if (isRawCompressionWord(r.formatSet))
        return r.formatSet;
    return !r.compression.empty() ? r.compression : (r.clearHdr ? "none" : "lossless_jpeg");
}

inline Rung modeRung(uint32_t width, uint32_t height, uint32_t bits, bool clearHdr)
{
    Rung r;
    r.width = width;
    r.height = height;
    r.bits = bits;
    r.clearHdr = clearHdr;
    return r;
}

inline bool fieldsAuto(const Rung &r)
{
    return r.upTo <= 0.0 && r.formatSet.empty() && r.log < 0;
}

struct Ladder {
    bool enabled = false;     // Dynamic resolution is on: Core honours the table
    bool tdnOff = false;      // dynres_tdn=off_in_4k: turn preview temporal denoise off for an unbinned mode, back on for a binned one
    std::vector<Rung> rungs;  // the enabled modes, empty = the default list; the order of use is tryOrder's, or the saved order when manualOrder
    bool manualOrder = false; // dynres_order=manual: the modes are tried in the saved order (the operator dragged them)
    // The WebUI's aspect filter on Activated sensor modes, the ratios as the card labels them ("16:9",
    // "2.39:1"); empty = All. Kept here so the camera remembers it; it never changes which mode runs.
    std::vector<std::string> aspects;
};

// What CameraController knows about one rung right now.
struct RungState {
    bool valid = false;        // a mode of this sensor (sanitiser keeps it in uncompressed cDNG)
    bool usable = false;       // the sanitiser keeps it in the current format and compression
    double modeCeiling = 0.0;  // the sanitiser's FPS ceiling (table, probe, lossless cap)
    // For the editor (filled when the reply is built, not by the chooser): the sensor window the mode reads,
    // in native pixels (the probe's crop rectangle), its binning, and the FPS ceiling in each format
    // (kFormatWords; 0 = the mode cannot run in that format).
    uint32_t windowWidth = 0;
    uint32_t windowHeight = 0;
    uint32_t binning = 0;
    uint32_t rawWidth = 0;      // the frame the sensor delivers for the mode (the probe's size); 0 = the rung's own size
    uint32_t rawHeight = 0;
    double ceilingBy[kFormatCount] = {};   // per kFormatWords
};

inline bool sameMode(const Rung &a, const Rung &b)
{
    return a.width == b.width && a.height == b.height && a.bits == b.bits && a.clearHdr == b.clearHdr;
}

// A step is a mode and a format: the same mode may be listed once per format (auto is one value).
inline bool sameStep(const Rung &a, const Rung &b)
{
    return sameMode(a, b) && a.formatSet == b.formatSet;
}

inline std::string classLabel(const Rung &r)  // "HDR16", "SDR12"
{
    return (r.clearHdr ? "HDR" : "SDR") + std::to_string(r.bits);
}

inline std::string label(const Rung &r)       // "4K Clear HDR 16-bit", "3840x2076 SDR 12-bit"
{
    const std::string size = (r.width == 3840 && r.height == 2160)
        ? std::string("4K") : std::to_string(r.width) + "x" + std::to_string(r.height);
    return size + (r.clearHdr ? " Clear HDR " : " SDR ") + std::to_string(r.bits) + "-bit";
}

// A list of modes as the settings and set_mode_ladder carry it: WIDTHxHEIGHT:BITS:hdr|sdr[:UPTO[:FORMAT[:LOG]]]
// joined by ",". The three last fields are the operator's overrides of the suggestion; empty or "auto" = suggested.
// UPTO is 1-280 fps, FORMAT none|lossless_jpeg|lossy_3to1|lossy_5to1|mlv|prores_hq|prores|prores_lt|prores_proxy|h264
// (empty = the Record format; the four first are the old compression words and mean the same), LOG on|off (the old ladder wrote 8, 10 or
// 12 for on and 0 for off). keepFields = false reads and drops them (an old mode_ladder.conf: its thresholds must not
// come back).
// Example: 3840x2160:16:hdr:25::on,3840x2160:12:sdr
inline bool parseModes(const std::string &text, std::vector<Rung> &out, std::string &error, bool keepFields = true)
{
    out.clear();
    std::stringstream list(text);
    std::string item;
    while (std::getline(list, item, ',')) {
        std::vector<std::string> f;
        std::stringstream fields(item);
        std::string part;
        while (std::getline(fields, part, ':'))
            f.push_back(part);
        Rung r;
        char *end = nullptr;
        const auto x = f.empty() ? std::string::npos : f[0].find('x');
        if (f.size() < 3 || f.size() > 6 || x == std::string::npos) {
            error = "\"" + item + "\": expected WIDTHxHEIGHT:BITS:hdr|sdr[:UPTO[:FORMAT[:LOG]]].";
            return false;
        }
        r.width = static_cast<uint32_t>(std::strtoul(f[0].c_str(), &end, 10));
        r.height = static_cast<uint32_t>(std::strtoul(f[0].c_str() + x + 1, &end, 10));
        r.bits = static_cast<uint32_t>(std::strtoul(f[1].c_str(), &end, 10));
        if (r.width == 0 || r.height == 0 || (r.bits != 10 && r.bits != 12 && r.bits != 16) ||
            (f[2] != "hdr" && f[2] != "sdr")) {
            error = "\"" + item + "\": size, bits (10, 12, 16) or hdr|sdr not understood.";
            return false;
        }
        r.clearHdr = f[2] == "hdr";
        if (keepFields) {
            const auto isAuto = [&](size_t i) { return i >= f.size() || f[i].empty() || f[i] == "auto"; };
            if (!isAuto(3)) {
                const double v = std::strtod(f[3].c_str(), &end);
                if (*end != '\0' || !(v >= 1.0 && v <= 280.0)) {
                    error = "\"" + item + "\": UPTO is 1 to 280 fps, or auto.";
                    return false;
                }
                r.upTo = v;
            }
            if (!isAuto(4)) {
                if (!isFormatWord(f[4])) {
                    error = "\"" + item + "\": format is none, lossless_jpeg, lossy_3to1, lossy_5to1, mlv, prores_hq, prores, "
                            "prores_lt, prores_proxy, h264 or auto.";
                    return false;
                }
                r.formatSet = f[4];
            }
            if (!isAuto(5)) {
                if (f[5] == "on" || f[5] == "8" || f[5] == "10" || f[5] == "12")
                    r.log = 1;
                else if (f[5] == "off" || f[5] == "0")
                    r.log = 0;
                else {
                    error = "\"" + item + "\": Log is on, off or auto.";
                    return false;
                }
            }
        }
        out.push_back(r);
    }
    if (out.empty()) {
        error = "Add at least one resolution.";
        return false;
    }
    return true;
}

inline std::string number(double v)
{
    std::ostringstream o;
    o << v;
    return o.str();
}

// The mode's key: WIDTHxHEIGHT:BITS:hdr|sdr, the short form of its text.
inline std::string modeKey(const Rung &r)
{
    return std::to_string(r.width) + "x" + std::to_string(r.height) + ":" + std::to_string(r.bits) + ":" +
           (r.clearHdr ? "hdr" : "sdr");
}

// The enabled steps as saved, joined by ",": the short form of a step while its three overrides are auto, else the
// long form with an empty field for each auto one (3840x2160:16:hdr:25::on).
inline std::string modesText(const std::vector<Rung> &rungs)
{
    std::string text;
    for (const auto &r : rungs) {
        text += (text.empty() ? "" : ",") + modeKey(r);
        if (fieldsAuto(r))
            continue;
        // Fields after the last one set are left out ("3840x2160:16:hdr:25", not "...:25::").
        std::string fields = ":" + (r.upTo > 0.0 ? number(r.upTo) : std::string()) + ":" +
                             r.formatSet + ":" + (r.log < 0 ? "" : r.log ? "on" : "off");
        while (!fields.empty() && fields.back() == ':')
            fields.pop_back();
        text += fields;
    }
    return text;
}

// The aspect filter's text: the card's ratio labels and bit depth labels joined by "," ("16:9,2.39:1,12-bit"), "" =
// All. At most kMaxAspects labels: a ratio of 1 to kMaxAspectLength characters from 0-9 . :, or 8-bit, 10-bit, 12-bit,
// 16-bit (a repeat is dropped); anything else is refused, so a hand edit or a damaged line can only mean All.
inline constexpr size_t kMaxAspects = 32;
inline constexpr size_t kMaxAspectLength = 16;

inline bool parseAspects(const std::string &text, std::vector<std::string> &out, std::string &error)
{
    out.clear();
    if (text.size() > kMaxAspects * (kMaxAspectLength + 1)) {
        error = "The aspect filter is too long.";
        return false;
    }
    std::stringstream list(text);
    std::string item;
    while (std::getline(list, item, ',')) {
        const bool bitDepth = item == "8-bit" || item == "10-bit" || item == "12-bit" || item == "16-bit";
        if (!bitDepth && (item.empty() || item.size() > kMaxAspectLength || item.find_first_not_of("0123456789.:") != std::string::npos)) {
            error = "\"" + item + "\": a filter label is written as the card shows it, such as 16:9, 2.39:1 or 12-bit.";
            out.clear();
            return false;
        }
        if (std::find(out.begin(), out.end(), item) != out.end())
            continue;
        if (out.size() == kMaxAspects) {
            error = "At most " + std::to_string(kMaxAspects) + " aspect ratios.";
            out.clear();
            return false;
        }
        out.push_back(item);
    }
    return true;
}

inline std::string aspectsText(const std::vector<std::string> &aspects)
{
    std::string text;
    for (size_t i = 0; i < aspects.size(); ++i)
        text += (i ? "," : "") + aspects[i];
    return text;
}

// A sensor mode the editor may add (from the probe), with its state in this format.
struct PoolEntry {
    Rung mode;
    RungState state;
    // The limits table's estimate for this mode on the storage in use (current levers and Log, the compression
    // Dynamic resolution would use for it): storageFps < 0 = no estimate (no row, cannot run, not a Pi 5).
    double storageFps = -1.0;
    unsigned storageMinutes = 0;
    std::string storageBasis;   // measured | derived | probable
    std::string storage;        // nvme | ssd
};

// What the Dynamic resolution pane shows about one step beside its cap: the table's own number and where it comes
// from, the sentence, and whether the step is ever chosen. CameraController fills it from the table.
struct StepInfo {
    double fps30 = 0.0;       // the table's number before the levers and the rounding; 0 = no row
    double fpsShort = 0.0;    // what the mode holds for takes up to about 8 minutes; 0 = none known
    unsigned minutes = 30;    // the take length fps30 is for: the longest measured, or 30 when not measured
    std::string basis;        // measured, derived, probable, unconfirmed, or sensor (no measurement)
    std::string wall;         // back end, encoder, drive, sensor or TDN
    std::string why;
    bool neverUsed = false;   // an earlier step already holds every fps this one does
    double upToSuggested = 0.0;               // the table's cap for this step with its compression and Log as set
    std::string compressionSuggested;         // the table cell's compression
    std::string format;                       // the step's format word as it records: the step's own, else the Record format's
    bool logEffective = false;                // Log in this step: the step's own, else the camera's
    bool logAvailable = false;                // the format can carry Log
    bool overMeasured = false;                // the step runs above the table's cap now (an UPTO above it is flagged by the step's own fields)
    std::vector<std::pair<std::string, double>> leverCaps;   // lever name -> this step's suggested cap with only that lever flipped (only levers that change it)
};

// A switch that moves the table's numbers; the camera or the application owns it and the operator flips it with
// existing commands. setOn and setOff are JSON as sent: one command object, or an array of them to send in order.
struct Lever {
    std::string name;       // tdn_off_in_4k, phase_lock, aids, split
    std::string label;
    bool on = false;
    bool optimal = false;   // the position that gives the table its best numbers; the suggested ladder's default
    std::string setOn;
    std::string setOff;
    std::string effect;
    std::string basis;      // measured, derived, probable or unconfirmed
};

// The get_mode_ladder / set_mode_ladder reply. running = 0-based rung index, -1 = off the ladder. info = one entry
// per rung of l, for the "steps" list.
inline std::string toJson(const Ladder &l, const std::vector<RungState> &s, int running,
                          const std::vector<StepInfo> &info, const std::vector<PoolEntry> &pool,
                          const std::vector<std::string> &errors, const std::vector<std::string> &warnings,
                          const std::vector<Lever> &levers = {}, unsigned targetMinutes = 25,
                          const std::string &recordFormat = "cdng", const std::string &recordFormatLabel = "cDNG",
                          const std::vector<std::string> &activated = {})
{
    const auto quote = [](const std::string &t) {  // labels and messages come from this file: ASCII
        std::string out = "\"";
        for (char c : t) {
            if (c == '"' || c == '\\')
                out += '\\';
            out += c;
        }
        return out + "\"";
    };
    const auto list = [&](const std::vector<std::string> &v) {
        std::string out = "[";
        for (size_t i = 0; i < v.size(); ++i)
            out += (i ? "," : "") + quote(v[i]);
        return out + "]";
    };
    const auto ceilings = [](const RungState &st) {
        std::string out = "{";
        for (size_t k = 0; k < kFormatCount; ++k)
            out += std::string(k ? "," : "") + "\"" + kFormatWords[k] + "\":" + number(st.ceilingBy[k]);
        return out + "}";
    };
    const auto mode = [&](const Rung &r, const RungState &st) {
        return "\"width\":" + std::to_string(r.width) + ",\"height\":" + std::to_string(r.height) +
               ",\"bits\":" + std::to_string(r.bits) + ",\"clear_hdr\":" + (r.clearHdr ? "true" : "false") +
               ",\"label\":" + quote(label(r)) + ",\"class\":" + quote(classLabel(r)) +
               ",\"compression\":" + quote(effectiveCompression(r)) +
               ",\"usable\":" + (st.usable ? "true" : "false") + ",\"mode_ceiling\":" + number(st.modeCeiling) +
               ",\"window_w\":" + std::to_string(st.windowWidth) + ",\"window_h\":" + std::to_string(st.windowHeight) +
               ",\"binning\":" + std::to_string(st.binning) +
               ",\"raw_width\":" + std::to_string(st.rawWidth ? st.rawWidth : r.width) +
               ",\"raw_height\":" + std::to_string(st.rawHeight ? st.rawHeight : r.height) + ",\"ceilings\":" + ceilings(st);
    };
    const auto ceilingOf = [](const RungState &st) { return st.usable ? std::max(st.modeCeiling, 0.0) : 0.0; };
    double top = 0.0;
    for (size_t i = 0; i < l.rungs.size() && i < s.size(); ++i)
        top = std::max(top, ceilingOf(s[i]));
    std::string out = "{\"enabled\":" + std::string(l.enabled ? "true" : "false") +
        ",\"tdn\":" + (l.tdnOff ? "\"off_in_4k\"" : "\"keep\"") +
        ",\"order\":" + (l.manualOrder ? "\"manual\"" : "\"auto\"") +
        ",\"record_format\":" + quote(recordFormat) + ",\"record_format_label\":" + quote(recordFormatLabel) +
        ",\"resolutions_text\":" + quote(modesText(l.rungs)) +
        ",\"activated\":" + list(activated) +
        ",\"aspects\":" + list(l.aspects) +
        ",\"ceiling\":" + number(top) + ",\"running_resolution\":" + std::to_string(running + 1) +
        ",\"resolutions\":[";
    double from = 0.0;  // a mode serves (from, ceiling]
    for (size_t i = 0; i < l.rungs.size() && i < s.size(); ++i) {
        const double ceiling = ceilingOf(s[i]);
        out += std::string(i ? "," : "") + "{" + mode(l.rungs[i], s[i]) + ",\"ceiling\":" + number(ceiling) +
               ",\"from\":" + number(from) + "}";
        from = std::max(from, ceiling);
    }
    out += "],\"steps\":[";
    from = 0.0;
    for (size_t i = 0; i < l.rungs.size() && i < s.size() && i < info.size(); ++i) {
        const double ceiling = ceilingOf(s[i]);
        const Rung &r = l.rungs[i];
        const char *logSet = r.log < 0 ? "auto" : r.log ? "on" : "off";
        out += std::string(i ? "," : "") + "{\"label\":" + quote(label(r)) +
               ",\"cap\":" + number(ceiling) + ",\"from\":" + number(from) + ",\"fps30\":" + number(info[i].fps30) +
               ",\"fps_short\":" + number(info[i].fpsShort) + ",\"minutes\":" + std::to_string(info[i].minutes) + ",\"basis\":" + quote(info[i].basis) +
               ",\"wall\":" + quote(info[i].wall) + ",\"never_used\":" + (info[i].neverUsed ? "true" : "false") +
               ",\"why\":" + quote(info[i].why) +
               ",\"mode\":" + quote(modeKey(r)) +
               ",\"key\":" + quote(modeKey(r) + (r.formatSet.empty() ? "" : ":" + r.formatSet)) +
               ",\"format_set\":" + quote(r.formatSet) + ",\"format\":" + quote(info[i].format) +
               ",\"format_label\":" + quote(formatLabel(info[i].format)) +
               ",\"up_to_set\":" + number(r.upTo > 0.0 ? r.upTo : 0.0) + ",\"up_to_suggested\":" + number(info[i].upToSuggested) +
               ",\"over_measured\":" + (info[i].overMeasured || (r.upTo > 0.0 && r.upTo > info[i].upToSuggested + 0.0005) ? "true" : "false") +
               ",\"compression_set\":" + quote(isRawCompressionWord(r.formatSet) ? r.formatSet : "") +
               ",\"compression_suggested\":" + quote(info[i].compressionSuggested) +
               ",\"compression\":" + quote(isRawCompressionWord(info[i].format) ? info[i].format : "") + ",\"ceilings\":" + ceilings(s[i]) +
               ",\"log_set\":\"" + logSet + "\",\"log\":" + (info[i].logEffective ? "true" : "false") +
               ",\"log_available\":" + (info[i].logAvailable ? "true" : "false") + ",\"lever_caps\":{";
        for (size_t k = 0; k < info[i].leverCaps.size(); ++k)
            out += std::string(k ? "," : "") + quote(info[i].leverCaps[k].first) + ":" + number(info[i].leverCaps[k].second);
        out += "}}";
        from = std::max(from, ceiling);
    }
    out += "],\"pool\":[";
    for (size_t i = 0; i < pool.size(); ++i)
        out += std::string(i ? "," : "") + "{" + mode(pool[i].mode, pool[i].state) +
               (pool[i].storageFps >= 0.0
                    ? ",\"storage_fps\":" + number(pool[i].storageFps) + ",\"storage_minutes\":" + std::to_string(pool[i].storageMinutes) +
                          ",\"storage_basis\":" + quote(pool[i].storageBasis) + ",\"storage\":" + quote(pool[i].storage)
                    : std::string()) + "}";
    out += "],\"errors\":" + list(errors) + ",\"warnings\":" + list(warnings) + ",\"target_minutes\":" + std::to_string(targetMinutes) +
           ",\"levers\":[";
    for (size_t i = 0; i < levers.size(); ++i) {
        const Lever &v = levers[i];
        out += std::string(i ? "," : "") + "{\"name\":" + quote(v.name) + ",\"label\":" + quote(v.label) +
               ",\"on\":" + (v.on ? "true" : "false") + ",\"optimal\":" + (v.optimal ? "true" : "false") +
               ",\"set_on\":" + v.setOn + ",\"set_off\":" + v.setOff +
               ",\"effect\":" + quote(v.effect) + ",\"basis\":" + quote(v.basis) + "}";
    }
    return out + "]}";
}

// The saved rungs that are modes of this sensor, in saved order. A saved rung the sensor lacks is a mode of another
// sensor (the list was saved on it): it stays in the saved text but is never listed or chosen here.
inline std::vector<Rung> nativeRungs(const Ladder &l, const std::vector<RungState> &s)
{
    std::vector<Rung> out;
    for (size_t i = 0; i < l.rungs.size() && i < s.size(); ++i)
        if (s[i].valid)
            out.push_back(l.rungs[i]);
    return out;
}

// One mode in or out of a saved list (enable_mode / disable_mode): enabling adds an auto step for a mode the list
// has no step of, at the end; disabling removes every step of the mode. Every other rung, including another
// sensor's, stays as saved.
inline void applyEdit(std::vector<Rung> &list, const std::vector<Rung> &edit, bool enable)
{
    for (const Rung &mode : edit) {
        const auto has = [&](const Rung &r) { return sameMode(r, mode); };
        if (enable && std::none_of(list.begin(), list.end(), has)) {
            Rung added = mode;   // a mode enabled by itself starts with every field on auto
            added.upTo = 0.0;
            added.formatSet.clear();
            added.log = -1;
            list.push_back(added);
        }
        else if (!enable)
            list.erase(std::remove_if(list.begin(), list.end(), has), list.end());
    }
}

// Errors refuse a save: a repeated mode, a mode this sensor does not have that the operator just sent. A rung
// in `saved` (the list as saved before this edit) that this sensor does not have is another sensor's: it is
// kept and skipped, with one warning. A warning is shown and saved.
inline void validateModes(const Ladder &l, const std::vector<RungState> &s,
                          std::vector<std::string> &errors, std::vector<std::string> &warnings,
                          const std::vector<Rung> &saved = {})
{
    size_t foreign = 0;
    for (size_t i = 0; i < l.rungs.size() && i < s.size(); ++i) {
        for (size_t j = 0; j < i; ++j)
            if (sameStep(l.rungs[i], l.rungs[j]))
                errors.push_back(label(l.rungs[i]) + (l.rungs[i].formatSet.empty() ? "" : " " + formatLabel(l.rungs[i].formatSet)) +
                                 " is listed twice.");
        if (!s[i].valid) {
            const bool carried = std::any_of(saved.begin(), saved.end(), [&](const Rung &r) { return sameStep(r, l.rungs[i]); });
            if (carried)
                ++foreign;
            else
                errors.push_back(label(l.rungs[i]) + " is not a mode of this sensor.");
        } else if (!s[i].usable)
            warnings.push_back(label(l.rungs[i]) + " is skipped in this format.");
    }
    if (foreign)
        warnings.push_back(std::to_string(foreign) + (foreign == 1 ? " saved mode belongs" : " saved modes belong") +
                           " to another sensor; kept for it and skipped on this one.");
}

// The ladder from the text of its settings (camera_settings.conf keys): the switch, the enabled modes and the
// aspect filter. A modes text that does not parse is an empty list, which means the default list; a bad filter
// is All.
inline Ladder fromText(bool enabled, const std::string &modes, const std::string &aspects, bool tdnOff = false,
                       bool manualOrder = false, bool keepFields = true)
{
    Ladder l;
    std::string error;
    l.enabled = enabled;
    l.tdnOff = tdnOff;
    l.manualOrder = manualOrder;
    if (!modes.empty() && !parseModes(modes, l.rungs, error, keepFields))
        l.rungs.clear();
    if (!parseAspects(aspects, l.aspects, error))
        l.aspects.clear();
    return l;
}

// mode_ladder.conf, the file the ladder lived in before camera_settings.conf held it: one key per line.
// Read only to take an old file over. A resolutions line with thresholds, compression and Log fields reads as its
// modes: the table decides the rest now.
inline Ladder parseFile(const std::string &text)
{
    bool enabled = false;
    std::string resolutions, aspects;
    std::stringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "enabled") enabled = value == "true";
        else if (key == "resolutions" || key == "rungs") resolutions = value;   // "rungs": the first name
        else if (key == "aspects") aspects = value;
    }
    return fromText(enabled, resolutions, aspects, false, false, /*keepFields=*/false);
}

// Dynamic resolution: one enabled mode with what the camera knows about it right now.
struct Candidate {
    Rung mode;
    bool usable = false;    // the sanitiser keeps it in the step's format
    std::string format;     // the step's format word as it records (kFormatWords): its own, else the Record format's
    bool crop = false;      // it reads a smaller window of the sensor than the full frame
    double cap = 0.0;       // the threshold: the fps up to which it is the mode chosen (its UPTO, else the table's step); 0 = not used. It chooses the mode, it never limits the fps
    double ceiling = 0.0;   // the sensor's own fps ceiling for it in its compression (the sanitiser's); 0 = not usable
};

// What a step serves: its UPTO when the operator set one, bounded by the mode's own ceiling in the step's compression
// (the sensor's limit, not a suggestion), else the table's cap. A step with UPTO set is usable even when the table
// says 0. usable = the sanitiser keeps the mode in this format.
inline double stepCap(const Rung &r, bool usable, double modeCeiling, double tableCap)
{
    if (!usable)
        return 0.0;
    return r.upTo > 0.0 ? std::min(r.upTo, std::max(modeCeiling, 0.0)) : tableCap;
}

// The order the modes are tried in, best first: Clear HDR before SDR, deeper bit depth, a mode of the full frame
// before a crop-in, more pixels first. Indexes into the candidates.
inline std::vector<size_t> tryOrder(const std::vector<Candidate> &c)
{
    std::vector<size_t> order(c.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&c](size_t a, size_t b) {
        const Rung &x = c[a].mode, &y = c[b].mode;
        if (x.clearHdr != y.clearHdr) return x.clearHdr;
        if (x.bits != y.bits) return x.bits > y.bits;
        if (c[a].crop != c[b].crop) return !c[a].crop;
        return uint64_t(x.width) * x.height > uint64_t(y.width) * y.height;
    });
    return order;
}

// The TDN option (dynres_tdn=off_in_4k): preview temporal denoise goes off when an unbinned mode (4K, a crop) is
// chosen, and comes back on for a binned one, but only if the option turned it off (restore). Off: nothing changes.
struct TdnChoice {
    bool tdn;
    bool restore;
};

inline TdnChoice tdnForMode(bool optionOn, bool unbinned, bool tdn, bool restore)
{
    if (optionOn && unbinned && tdn)
        return { false, true };
    if (optionOn && !unbinned && restore)
        return { true, false };
    return { tdn, restore };
}

// The order Dynamic resolution tries the candidates in: tryOrder's, or as saved when the operator set the order.
inline std::vector<size_t> useOrder(const std::vector<Candidate> &c, bool manual)
{
    if (!manual)
        return tryOrder(c);
    std::vector<size_t> order(c.size());
    for (size_t i = 0; i < order.size(); ++i)
        order[i] = i;
    return order;
}

// The first usable mode in that order whose threshold reaches targetFps (upper bound inclusive). If none does, the
// usable mode with the highest threshold (the first of equals); the fps is then kept, not clamped to it. An index into the candidates; -1 when none is usable.
inline int chooseMode(const std::vector<Candidate> &c, double targetFps, bool manualOrder = false)
{
    int best = -1;
    double bestCap = 0.0;
    for (const size_t i : useOrder(c, manualOrder)) {
        if (!c[i].usable || c[i].cap <= 0.0)
            continue;
        if (c[i].cap >= targetFps - 0.0005)
            return static_cast<int>(i);
        if (c[i].cap > bestCap) {
            bestCap = c[i].cap;
            best = static_cast<int>(i);
        }
    }
    return best;
}

} // namespace apertar::ladder
