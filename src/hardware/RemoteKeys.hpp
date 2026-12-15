#pragma once
// The key rules of [m5_remote] (see RemoteSticks.hpp), apart so HardwareConfigText.hpp can check set_controls edits.
#include "hardware/ActionCatalog.hpp"

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

namespace apertar::remotes {


inline constexpr std::string_view kSection = "m5_remote";
inline constexpr std::string_view kSettings[] = {"tally", "drop_blink", "stay_awake", "hdmi_battery", "grove", "neorotary4",
                                                 "screen_rotation", "screen_background"};
inline constexpr std::string_view kPushInputs[] = {"a", "b", "g32", "g33"};
inline constexpr std::string_view kEncoderInputs[] = {"enc0", "enc1", "enc2", "enc3"};
inline constexpr std::string_view kPotInputs[] = {"pot0", "pot1"};
inline constexpr std::string_view kPushSuffixes[] = {"", "_single", "_double", "_triple", "_hold"};
inline constexpr std::string_view kPotSuffixes[] = {"", "_min", "_max", "_step", "_mode"};
inline constexpr std::string_view kGroveModes[] = {"auto", "none", "buttons", "pot", "pots", "encoder", "neorotary4"};

// A stick's id: its Wi-Fi MAC as 12 lower-case hex digits.
inline bool validId(std::string_view id)
{
    if (id.size() != 12) return false;
    for (const char c : id)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// A name: 1-20 of a-z, 0-9 and -, starting with a letter or digit.
inline bool validName(std::string_view name)
{
    if (name.empty() || name.size() > 20 || name.front() == '-') return false;
    for (const char c : name)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

// The name as the file's keys spell it.
inline std::string keyPrefix(std::string_view name) { return hardware::actions::normalizeToken(name); }

inline bool oneOf(std::string_view value, std::initializer_list<std::string_view> list)
{
    for (const auto item : list)
        if (value == item) return true;
    return false;
}

template <size_t N>
inline bool inList(std::string_view value, const std::string_view (&list)[N])
{
    for (const auto item : list)
        if (value == item) return true;
    return false;
}

inline bool pushInput(std::string_view input) { return inList(input, kPushInputs); }
inline bool encoderInput(std::string_view input) { return inList(input, kEncoderInputs); }
inline bool potInput(std::string_view input) { return inList(input, kPotInputs); }
inline bool knownInput(std::string_view input) { return pushInput(input) || encoderInput(input) || potInput(input); }

// The part of a key after "<name>_": a setting, or an input with its suffix.
inline bool knownField(std::string_view field)
{
    if (inList(field, kSettings)) return true;
    for (const auto input : kPushInputs)
        if (field.substr(0, input.size()) == input && inList(field.substr(input.size()), kPushSuffixes)) return true;
    for (const auto input : kEncoderInputs)
        if (field.substr(0, input.size()) == input &&
            (inList(field.substr(input.size()), kPushSuffixes) || oneOf(field.substr(input.size()), {"_cw", "_ccw"})))
            return true;
    for (const auto input : kPotInputs)
        if (field.substr(0, input.size()) == input && inList(field.substr(input.size()), kPotSuffixes)) return true;
    return false;
}

// The keys set_controls may write in [m5_remote].
inline bool knownKey(std::string_view key)
{
    if (key == "enabled") return true;
    if (key.substr(0, 6) == "stick_") return validId(key.substr(6));
    for (size_t pos = key.find('_'); pos != std::string_view::npos; pos = key.find('_', pos + 1))
        if (pos > 0 && knownField(key.substr(pos + 1))) return true;
    return false;
}

// A gesture from the stick as the suffix of its key: press "", single "_single", ..., cw "_cw".
inline std::optional<std::string> gestureSuffix(std::string_view gesture)
{
    if (gesture == "press") return std::string();
    if (oneOf(gesture, {"single", "double", "triple", "hold", "cw", "ccw"})) return "_" + std::string(gesture);
    return std::nullopt;
}

} // namespace apertar::remotes
