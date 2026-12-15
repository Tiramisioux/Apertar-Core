#pragma once
// M5Stick remotes (Tiramisioux/apertar-remote, firmware 2): the [m5_remote] section of the hardware file and the
// sticks Core has heard from. A stick says hello with its id (its Wi-Fi MAC) and sends each input as a gesture, a
// turn or a value; the file says what that does. A stick is in use once the file names its id
// (stick_<id>=<name>). Sticks with the same name share one setup and act together (top and side handle).
//
//   [m5_remote]
//   enabled=true
//   stick_94b97e8d8c60=apertar-remote0
//   apertar_remote0_tally=true            # red LED while recording
//   apertar_remote0_drop_blink=true       # the tally blinks while the take drops frames (2 s at least)
//   apertar_remote0_stay_awake=false      # Wi-Fi at full speed all the time (else light sleep between uses)
//   apertar_remote0_hdmi_battery=off      # on the HDMI output: off | percent | time (minutes left)
//   apertar_remote0_grove=auto            # auto|none|buttons|pot|pots|encoder|neorotary4
//   apertar_remote0_neorotary4=camera     # camera: the knobs follow [neorotary4]; own: the keys below
//   apertar_remote0_screen_rotation=0     # the stick's screen turned 0|90|180|270 degrees clockwise (90, 270: portrait)
//   apertar_remote0_screen_background=black  # the stick's screen background: black | white
//   apertar_remote0_a=record_toggle       # Press; _single _double _triple _hold; encoders also _cw _ccw
//   apertar_remote0_pot0=wb               # + _min _max _step _mode, as [grove_analog] a0
//
// Keys spell the name as the file reads it (lower case, - as _): apertar-remote0 -> apertar_remote0.
#include "hardware/HardwareConfigText.hpp"
#include "hardware/RemoteKeys.hpp"

#include <chrono>
#include <map>
#include <optional>
#include <string>

namespace apertar::remotes {

struct Setup {
    std::string name;
    bool tally = true;
    bool dropBlink = true;
    bool stayAwake = false;
    std::string hdmiBattery = "off";     // off | percent | time; true reads as percent
    std::string grove = "auto";
    std::string neorotary4 = "camera";   // camera: [neorotary4]'s keys; own: this name's keys
    int screenRotation = 0;              // 0 | 90 | 180 | 270, clockwise
    std::string screenBackground = "black";  // black | white
};

inline bool sectionEnabled(const hwconf::Document &doc)
{
    const auto value = hwconf::valueOf(doc, kSection, "enabled");
    return !value || hwconf::truthy(*value, true);
}

// id -> name, from stick_<id>= lines.
inline std::map<std::string, std::string> namesById(const hwconf::Document &doc)
{
    std::map<std::string, std::string> names;
    for (const auto &line : doc.lines)
        if (line.kind == hwconf::Kind::Key && line.section == kSection && line.key.rfind("stick_", 0) == 0 &&
            validId(line.key.substr(6)) && !line.value.empty() && line.value != "none")
            names[line.key.substr(6)] = line.value;
    return names;
}

inline std::optional<std::string> value(const hwconf::Document &doc, std::string_view name, std::string_view field)
{
    auto v = hwconf::valueOf(doc, kSection, keyPrefix(name) + "_" + std::string(field));
    if (v && (v->empty())) return std::nullopt;
    return v;
}

inline Setup setupFor(const hwconf::Document &doc, const std::string &name)
{
    Setup setup;
    setup.name = name;
    auto flag = [&](std::string_view field, bool fallback) {
        const auto v = value(doc, name, field);
        return v ? hwconf::truthy(*v, fallback) : fallback;
    };
    setup.tally = flag("tally", true);
    setup.dropBlink = flag("drop_blink", true);
    setup.stayAwake = flag("stay_awake", false);
    if (const auto h = value(doc, name, "hdmi_battery")) {
        if (*h == "percent" || *h == "time") setup.hdmiBattery = *h;
        else if (hwconf::truthy(*h, false)) setup.hdmiBattery = "percent";
    }
    if (const auto g = value(doc, name, "grove"); g && inList(*g, kGroveModes)) setup.grove = *g;
    if (const auto n = value(doc, name, "neorotary4"); n && (*n == "camera" || *n == "own")) setup.neorotary4 = *n;
    if (const auto r = value(doc, name, "screen_rotation"); r && (*r == "90" || *r == "180" || *r == "270"))
        setup.screenRotation = std::stoi(*r);
    if (const auto b = value(doc, name, "screen_background"); b && *b == "white") setup.screenBackground = *b;
    return setup;
}

// What the stick last told Core (remote_hello).
struct Seen {
    std::string id, suggested, board, firmware, inputs, grove, ip;
    int rssi = 0, batteryMv = 0, batteryPercent = -1, minutesLeft = -1;
    bool usb = false, charging = false, stayAwake = false;
    std::chrono::steady_clock::time_point at{};
};

} // namespace apertar::remotes
