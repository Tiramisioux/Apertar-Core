#pragma once

// Autofocus for a lens Core drives (the Pinefeat CEF168 on an IMX477): libcamera's Raspberry Pi AF algorithm runs only
// when the tuning file has an "rpi.af" section, and the stock imx477 files have none. withLensAf() keeps a copy of the
// tuning file with the section added, the way previewTuningPath() keeps one without tdn. The section is built from the
// working lens's calibration (Pinefeat's calibrate tool prints the same numbers): its "map" (inverse focus distance in
// m^-1, lens position, ...) and "step_frames". Core loads the copy whenever such a lens is mounted, in every AF mode.
// Once started, the algorithm writes its lens position to the board on every frame, in manual mode too, so Core moves
// focus through libcamera's LensPosition (inverseDistanceAt) while the camera runs; a write to the board alone returns
// to the algorithm's position on the next frame.

#include "camera/TuningTdnStrip.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace apertar::tuning {

struct LensAf {
    std::vector<double> map;   // inverse distance (m^-1), lens position, ... with the inverse distance ascending
    unsigned stepFrames = 4;   // frames the lens gets to settle between focus steps
};

// The lens's AF data, or nothing when no lens with a usable focus range is mounted. Core sets the source at start
// (before the camera starts); the camera asks it at every pipeline start.
inline std::function<std::optional<LensAf>()> &lensAfSource()
{
    static std::function<std::optional<LensAf>()> source;
    return source;
}

inline std::optional<LensAf> currentLensAf()
{
    const auto &source = lensAfSource();
    if (!source)
        return std::nullopt;
    std::optional<LensAf> af = source();
    if (af && (af->map.size() < 4 || af->map.size() % 2 != 0))
        return std::nullopt;
    return af;
}

// The inverse distance (m^-1) that puts the lens at a board position, from the map: libcamera's LensPosition for a
// manual move. A position outside the map gives the map's nearest end.
inline std::optional<double> inverseDistanceAt(const LensAf &af, double position)
{
    const std::vector<double> &map = af.map;
    if (map.size() < 4 || map.size() % 2 != 0)
        return std::nullopt;
    double best = map[0];
    double bestGap = std::abs(position - map[1]);
    for (size_t i = 0; i + 3 < map.size(); i += 2) {
        const double d0 = map[i], p0 = map[i + 1], d1 = map[i + 2], p1 = map[i + 3];
        if (p0 != p1 && position >= std::min(p0, p1) && position <= std::max(p0, p1))
            return d0 + (position - p0) * (d1 - d0) / (p1 - p0);
        if (std::abs(position - p1) < bestGap) {
            bestGap = std::abs(position - p1);
            best = d1;
        }
    }
    return best;
}

namespace af_detail {

inline std::string number(double value)
{
    char text[32];
    std::snprintf(text, sizeof text, "%.6g", value);
    return text;
}

} // namespace af_detail

// One element of the "algorithms" list: {"rpi.af": {...}} with the "normal" range and speed only, as Pinefeat's
// example has it. The default lens position is 1 m (1.0 m^-1, as the imx708 files), inside the lens's range.
// The speeds differ from Pinefeat's example (2026-12-03, Canon EF-S 10-22 at 25 fps): with contrast AF only, every
// retrigger is a full sweep, and continuous mode swept again every few seconds. A rescan here needs the contrast to fall
// below 60 % (0.8) for 25 frames (10), the coarse sweep takes 0.3 m^-1 steps (0.2), and the lens gets at least
// kLensAfMinStepFrames frames per step (the read-back during a move showed out-of-range positions). max_slew 0.5 m^-1 a
// frame (2.0) makes the move to the found focus a glide over about half a second instead of a jump.
inline std::string lensAfSection(const LensAf &af)
{
    using af_detail::number;
    const double low = af.map.front();
    const double high = af.map[af.map.size() - 2];
    const double fallback = std::clamp(1.0, std::min(low, high), std::max(low, high));
    constexpr unsigned kLensAfMinStepFrames = 6;
    const unsigned stepFrames = std::max(af.stepFrames, kLensAfMinStepFrames);
    std::string map;
    for (size_t i = 0; i < af.map.size(); ++i)
        map += (i ? ", " : "") + number(af.map[i]);
    return "{\n"
           "            \"rpi.af\":\n"
           "            {\n"
           "                \"ranges\": { \"normal\": { \"min\": " + number(low) + ", \"max\": " + number(high) +
           ", \"default\": " + number(fallback) + " } },\n"
           "                \"speeds\": { \"normal\": { \"step_coarse\": 0.3, \"step_fine\": 0.05, \"contrast_ratio\": 0.75, "
           "\"retrigger_ratio\": 0.6, \"retrigger_delay\": 25, \"pdaf_gain\": 0.0, \"pdaf_squelch\": 0.0, \"max_slew\": 0.5, "
           "\"pdaf_frames\": 0, \"dropout_frames\": 0, \"step_frames\": " + std::to_string(stepFrames) + " } },\n"
           "                \"conf_epsilon\": 0,\n"
           "                \"conf_thresh\": 0,\n"
           "                \"conf_clip\": 0,\n"
           "                \"skip_frames\": 5,\n"
           "                \"check_for_ir\": false,\n"
           "                \"map\": [ " + map + " ]\n"
           "            }\n"
           "        }";
}

enum class AfInsertStatus { Inserted, HasAf, Failed };

struct AfInsertResult {
    AfInsertStatus status = AfInsertStatus::Failed;
    std::string text;
    std::string reason;
};

// The tuning text with `section` added to "algorithms": before rpi.hdr when there is one (where Pinefeat puts it, after
// rpi.sharpen), else after the last algorithm. A file that has rpi.af is left as it is.
inline AfInsertResult insertLensAf(const std::string &text, const std::string &section)
{
    using namespace tdn_detail;
    AfInsertResult result;
    Node root;
    if (!Parser(text).parse(root) || root.type != '{') {
        result.reason = "not a JSON object";
        return result;
    }
    const Node *algorithms = find(root, "algorithms");
    if (!algorithms || algorithms->type != '[' || algorithms->elems.empty()) {
        result.reason = "no algorithms list";
        return result;
    }
    const Node *before = nullptr;
    for (const Node &elem : algorithms->elems) {
        if (find(elem, "rpi.af")) {
            result.status = AfInsertStatus::HasAf;
            return result;
        }
        if (!before && find(elem, "rpi.hdr"))
            before = &elem;
    }
    if (before)
        result.text = text.substr(0, before->start) + section + ",\n        " + text.substr(before->start);
    else
        result.text = text.substr(0, algorithms->elems.back().end) + ",\n        " + section +
            text.substr(algorithms->elems.back().end);
    result.status = AfInsertStatus::Inserted;
    return result;
}

// The tuning file Core hands to libcamera for autofocus: a copy of `source` with the lens's rpi.af, in
// $HOME/.cache/apertar-core/tuning/<stem>_af.json. Returns `source` itself when it has rpi.af already or anything
// fails; `note` then says why (empty on success). The copy is regenerated when the source or the section changed.
inline std::string withLensAf(const std::string &source, const LensAf &af, Pipeline pipeline, std::string &note)
{
    using namespace tdn_detail;
    note.clear();
    if (source.empty()) {
        note = "libcamera default tuning: no file to add rpi.af to";
        return source;
    }
    const char *home = std::getenv("HOME");
    if (!home || !*home) {
        note = "no HOME: the tuning file stays without rpi.af";
        return source;
    }
    const std::filesystem::path sourcePath(source);
    const std::filesystem::path directory = std::filesystem::path(home) / ".cache" / "apertar-core" / "tuning";
    const std::filesystem::path target = directory / (sourcePath.stem().string() + "_af.json");
    const std::filesystem::path sidecar = directory / (sourcePath.stem().string() + "_af.json.src");
    const std::string section = lensAfSection(af);
    const std::string identity = identityOf(sourcePath) + section + "\n";

    std::string current;
    if (readFile(sidecar, current) && current == identity) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(target, ec) && compatibleFile(target, pipeline))
            return target.string();
    }
    std::string text;
    if (!readFile(sourcePath, text)) {
        note = "could not read " + source + ": the tuning file stays without rpi.af";
        return source;
    }
    const AfInsertResult inserted = insertLensAf(text, section);
    if (inserted.status == AfInsertStatus::HasAf) {
        note = "the tuning file has its own rpi.af: using it";
        return source;
    }
    if (inserted.status == AfInsertStatus::Failed) {
        note = "could not add rpi.af (" + inserted.reason + "): the tuning file stays without it";
        return source;
    }
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
        note = "could not create " + directory.string() + ": the tuning file stays without rpi.af";
        return source;
    }
    std::string why;
    if (!writeFileAtomic(target, inserted.text, true, pipeline, why)) {
        note = "could not store the tuning file with rpi.af (" + why + "): using it without";
        return source;
    }
    if (!writeFileAtomic(sidecar, identity, false, pipeline, why))
        note = "rpi.af copy written, but its source stamp was not (" + why + ")";
    return target.string();
}

} // namespace apertar::tuning
