// The IMX283 sensor modes Core offers: the 57 non-experimental modes of the cinemate-port driver
// (Tiramisioux/imx283-v4l2-driver, branch cinemate-port, commit cinemate-port@68b7dc9, experimental_modes=0). The table matches the
// driver's mode tables at 68b7dc9, the build on the rig since 2026-11-10 (they are the same in
// cinemate-modes cb925e5); recheck it when the driver changes. Pure, std only;
// host-tested by tools/imx283_modes_test.cpp.
//
// Core's resolution is the ACTIVE picture. The driver delivers a larger TRANSPORT frame: the active
// picture sits after the optical-black columns on the LEFT and ends above the optical-black rows at
// the BOTTOM (both zero-filled), so the active picture starts at (0 + hob, 0) in the frame:
//   transport = active + (96, 16) at 1x1, (48, 4) at 2x2, (32, 4) at 3x3.
// floorFps is the driver's frame-rate floor with crop_vmax=0; the sensor probe may report less
// (the ISP pixel-rate clamp), Core uses the lower of the two.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace apertar::imx283 {

struct Size {
    uint32_t width = 0;
    uint32_t height = 0;
};

struct Mode {
    uint32_t bits;      // sensor bit depth: 12 (MODE_0/2/2A/3) or 10 (MODE_1/1A/1C)
    uint32_t binning;   // 1, 2 or 3 (per axis)
    uint32_t width;     // active picture
    uint32_t height;
    double floorFps;
};

inline constexpr std::array<Mode, 57> kModes{{
    // 12-bit
    {12, 1, 5472, 3648, 21.401}, {12, 2, 2736, 1824, 51.796}, {12, 3, 1824, 1216, 60.362},
    {12, 1, 3648, 3648, 21.401}, {12, 1, 4864, 3648, 21.401}, {12, 1, 5016, 3648, 21.401},
    {12, 1, 5472, 3080, 21.401}, {12, 1, 5472, 2956, 21.401}, {12, 1, 5472, 2880, 21.401},
    {12, 1, 5472, 2736, 21.401}, {12, 1, 5472, 2488, 21.401}, {12, 1, 5472, 2464, 21.401},
    {12, 1, 5472, 2328, 21.401}, {12, 1, 5472, 2288, 21.401}, {12, 1, 5472, 2188, 21.401},
    {12, 1, 5472, 2144, 21.401},
    {12, 2, 1824, 1824, 51.796}, {12, 2, 2432, 1824, 51.796}, {12, 2, 2508, 1824, 51.796},
    {12, 2, 2736, 1540, 60.271}, {12, 2, 2736, 1478, 60.271}, {12, 2, 2736, 1440, 60.271},
    {12, 2, 2736, 1368, 60.271}, {12, 2, 2736, 1244, 60.271}, {12, 2, 2736, 1232, 60.271},
    {12, 2, 2736, 1164, 60.271}, {12, 2, 2736, 1144, 60.271}, {12, 2, 2736, 1094, 60.271},
    {12, 2, 2736, 1072, 60.271},
    {12, 3, 1216, 1216, 60.362}, {12, 3, 1620, 1216, 60.362}, {12, 3, 1672, 1216, 60.362},
    {12, 3, 1820, 1024, 60.362}, {12, 3, 1824, 984, 60.362},  {12, 3, 1824, 960, 60.362},
    {12, 3, 1824, 912, 60.362},  {12, 3, 1824, 828, 60.362},  {12, 3, 1824, 820, 60.362},
    {12, 3, 1824, 776, 60.362},  {12, 3, 1824, 764, 60.362},  {12, 3, 1820, 728, 60.362},
    {12, 3, 1824, 716, 60.362},
    // 10-bit
    {10, 1, 5472, 3648, 25.48},  {10, 1, 5472, 3076, 30.173}, {10, 1, 3840, 2160, 60.16},
    {10, 1, 3648, 3648, 25.48},  {10, 1, 4864, 3648, 25.48},  {10, 1, 5016, 3648, 25.48},
    {10, 1, 5472, 2956, 30.173}, {10, 1, 5472, 2880, 30.173}, {10, 1, 5472, 2736, 30.173},
    {10, 1, 5472, 2488, 30.173}, {10, 1, 5472, 2464, 30.173}, {10, 1, 5472, 2328, 30.173},
    {10, 1, 5472, 2288, 30.173}, {10, 1, 5472, 2188, 30.173}, {10, 1, 5472, 2144, 30.173},
}};

// The optical-black columns (leading, left) and rows (trailing, bottom) a binning adds to the active picture.
inline constexpr Size opticalBlack(uint32_t binning)
{
    return binning == 2 ? Size{48, 4} : binning == 3 ? Size{32, 4} : Size{96, 16};
}

inline constexpr Size transportOf(const Mode &mode)
{
    const Size black = opticalBlack(mode.binning);
    return Size{mode.width + black.width, mode.height + black.height};
}

// The mode with this ACTIVE size at this bit depth, or nullptr.
inline const Mode *find(uint32_t bits, uint32_t width, uint32_t height)
{
    for (const Mode &mode : kModes)
        if (mode.bits == bits && mode.width == width && mode.height == height)
            return &mode;
    return nullptr;
}

// The mode whose TRANSPORT size (what the driver and the probe call the mode) is this, or nullptr.
inline const Mode *findTransport(uint32_t bits, uint32_t width, uint32_t height)
{
    for (const Mode &mode : kModes) {
        const Size transport = transportOf(mode);
        if (mode.bits == bits && transport.width == width && transport.height == height)
            return &mode;
    }
    return nullptr;
}

// Whether this active size is a mode at any bit depth.
inline bool isActiveSize(uint32_t width, uint32_t height)
{
    return find(12, width, height) || find(10, width, height);
}

// The active size of a transport size, nullopt-like {0,0} when it is no mode.
inline Size activeOfTransport(uint32_t bits, uint32_t width, uint32_t height)
{
    const Mode *mode = findTransport(bits, width, height);
    return mode ? Size{mode->width, mode->height} : Size{};
}

// 1920x1080 and 4K (and their padded forms) are what the other sensors call "full HD" and "UHD".
inline constexpr bool isGenericAlias(uint32_t width, uint32_t height)
{
    return (width == 1920 && height == 1080) || (width == 1928 && height == 1090) ||
           (width == 3840 && height == 2160) || (width == 3856 && height == 2180);
}

// The driver's fps floor for an active size at a bit depth; 0 when it is no mode.
inline double floorFps(uint32_t bits, uint32_t width, uint32_t height)
{
    const Mode *mode = find(bits == 10 ? 10 : 12, width, height);
    return mode ? mode->floorFps : 0.0;
}

// The resolution picker's bases: one per readout, the full picture of a bit depth and binning, plus the 10-bit
// 3840x2160 window (MODE_1C, narrower and shorter than the full sensor, so no crop of it). Labelled by width.
struct Base {
    uint32_t bits;
    uint32_t binning;
    uint32_t width;
    uint32_t height;
    const char *label;
};

inline constexpr std::array<Base, 5> kBases{{
    {12, 1, 5472, 3648, "5.4K"}, {12, 2, 2736, 1824, "2.7K"}, {12, 3, 1824, 1216, "1.8K"},
    {10, 1, 5472, 3648, "5.4K"}, {10, 1, 3840, 2160, "4K"},
}};

// The base a mode belongs to: the window's own base, else the first base of its bit depth and binning.
inline const Base *baseOf(const Mode &mode)
{
    for (const Base &base : kBases)
        if (base.bits == mode.bits && base.width == mode.width && base.height == mode.height)
            return &base;
    for (const Base &base : kBases)
        if (base.bits == mode.bits && base.binning == mode.binning)
            return &base;
    return nullptr;
}

// The frame ratio of a size: the nearest of the picker's labels (every mode is within 0.3 % of one).
inline constexpr std::array<const char *, 14> kRatioLabels{{"1:1", "4:3", "1.37:1", "3:2", "16:9", "1.85:1", "1.90:1",
                                                            "2.00:1", "2.20:1", "2.22:1", "2.35:1", "2.39:1", "2.50:1", "2.55:1"}};
inline constexpr std::array<double, 14> kRatioValues{{1.0, 4.0 / 3.0, 1.375, 1.5, 16.0 / 9.0, 1.85, 1.9,
                                                     2.0, 2.2, 2.2222, 2.35, 2.39, 2.5, 2.55}};

inline size_t ratioIndex(uint32_t width, uint32_t height)
{
    const double ratio = height ? double(width) / double(height) : 0.0;
    size_t best = 0;
    for (size_t i = 1; i < kRatioValues.size(); ++i) {
        const double d = kRatioValues[i] - ratio;
        const double b = kRatioValues[best] - ratio;
        if (d * d < b * b)
            best = i;
    }
    return best;
}

inline const char *ratioLabel(uint32_t width, uint32_t height)
{
    return kRatioLabels[ratioIndex(width, height)];
}

// The 10-bit 3840x2160 window (MODE_1C): a 1:1 readout narrower and shorter than the sensor, in its middle.
inline constexpr bool isWindow(const Mode &mode)
{
    return mode.binning == 1 && mode.width < 5472 && mode.height < 3648;
}

// The active size Core uses for a request at a bit depth (10 or 12; anything else counts as 12), binning 0 = any
// readout. A size that is a mode there stays. The generic full HD / UHD aliases become 2736x1540 at 12-bit (the
// 16:9 mode of the 2x2 readout). Any other size keeps its frame: the mode with the nearest ratio, then the nearest
// size (squared distance, the first in the table on a tie); the window only when asked for. So a change of bit depth
// keeps the picture: 2736x1540 at 10-bit is 5472x3076. Idempotent.
inline Size normalise(Size requested, uint32_t bits, uint32_t binning = 0)
{
    bits = bits == 10 ? 10 : 12;
    const Mode *exact = find(bits, requested.width, requested.height);
    if (exact && (!binning || exact->binning == binning))
        return requested;
    if (bits == 12 && isGenericAlias(requested.width, requested.height))
        return Size{2736, 1540};
    const size_t wanted = ratioIndex(requested.width, requested.height);
    const Mode *best = nullptr;
    size_t bestRatio = 0;
    uint64_t bestDistance = 0;
    for (const Mode &mode : kModes) {
        if (mode.bits != bits || isWindow(mode) || (binning && mode.binning != binning))
            continue;
        const size_t index = ratioIndex(mode.width, mode.height);
        const size_t ratio = index > wanted ? index - wanted : wanted - index;
        const int64_t dw = static_cast<int64_t>(mode.width) - static_cast<int64_t>(requested.width);
        const int64_t dh = static_cast<int64_t>(mode.height) - static_cast<int64_t>(requested.height);
        const uint64_t distance = static_cast<uint64_t>(dw * dw + dh * dh);
        if (!best || ratio < bestRatio || (ratio == bestRatio && distance < bestDistance)) {
            best = &mode;
            bestRatio = ratio;
            bestDistance = distance;
        }
    }
    return best ? Size{best->width, best->height} : requested;
}

// One base of the picker and the sizes it offers, by ratio (1:1 first).
struct Choice {
    const Base *base = nullptr;
    std::vector<Size> sizes;
};

// The picker's bases at a bit depth (10, else 12), binning 0 = every readout, with the modes keep(mode) lets through.
// Bases in kBases order; a base with no size left is skipped.
template <typename Keep>
inline std::vector<Choice> choices(uint32_t bits, uint32_t binning, Keep keep)
{
    bits = bits == 10 ? 10 : 12;
    std::vector<Choice> out;
    for (const Base &base : kBases) {
        if (base.bits != bits || (binning && base.binning != binning))
            continue;
        Choice choice;
        choice.base = &base;
        for (const Mode &mode : kModes)
            if (mode.bits == bits && baseOf(mode) == &base && keep(mode))
                choice.sizes.push_back(Size{mode.width, mode.height});
        std::stable_sort(choice.sizes.begin(), choice.sizes.end(), [](const Size &a, const Size &b) {
            return ratioIndex(a.width, a.height) < ratioIndex(b.width, b.height);
        });
        if (!choice.sizes.empty())
            out.push_back(std::move(choice));
    }
    return out;
}

} // namespace apertar::imx283
