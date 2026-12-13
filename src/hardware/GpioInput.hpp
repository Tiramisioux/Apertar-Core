#pragma once

#include "hardware/ButtonGesture.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace apertar {

class GpioInput {
public:
    using ActionCallback = std::function<void(const std::string &)>;
    using PressCallback = std::function<bool(const std::string &)>;   // true: the press woke the camera, nothing else follows

    explicit GpioInput(PressCallback actionCallback, ActionCallback rotationCallback = {});
    // Called with "section|key" each time a control fires, mapped or not (the WebUI's Listen). Set before start().
    void setSeenCallback(ActionCallback seenCallback) { seenCallback_ = std::move(seenCallback); }
    ~GpioInput();

    bool start();
    void stop();

    bool enabled() const;
    std::string configPath() const;
    std::string lastError() const;

private:
    friend struct HardwareInputTestAccess;
    struct ButtonMapping {
        int gpio = -1;
        std::string action;       // press (dN)
        std::string single;       // dN_single, dN_double, dN_triple, dN_hold: counted like Cinemate (ButtonGesture)
        std::string doubleClick;
        std::string triple;
        std::string hold;
    };

    // [gpio_switches]: one pin is a two-way switch (switchN_off, switchN_on), two pins a three-way switch
    // (switchN_position0: first pin closed, position1: neither, position2: second pin closed).
    struct SwitchMapping {
        int index = -1;
        std::vector<int> pins;
        std::array<std::string, 3> positions;   // two-way: off, on
    };

    struct EncoderMapping {
        int gpioA = -1;
        int gpioB = -1;
        int pressGpio = -1;
        std::string clockwise;
        std::string counterClockwise;
        std::string press;
        std::string pressSingle;   // encoderN_single, _double, _triple, _hold: the push counted like a button
        std::string pressDouble;
        std::string pressTriple;
        std::string pressHold;
        std::string heldClockwise;          // encoderN_held_cw, _held_ccw: turned while the push is held
        std::string heldCounterClockwise;
        bool invertDirection = false;
        int stepsPerEvent = 4;
        int index = -1;
    };

    struct Config {
        bool configured = false;
        bool enabled = false;
        std::string chipPath = "auto";
        bool activeLow = true;
        bool invertOnStart = false;   // [gpio_buttons] only: a button pressed at start is taken as normally closed (1-0-1)
        std::string pull = "up";
        int pollMs = 12;
        int debounceMs = 60;
        std::vector<ButtonMapping> buttons;
        std::vector<EncoderMapping> encoders;
        std::vector<SwitchMapping> switches;
        std::string configPath;
    };

    struct RuntimeButton {
        int lineIndex = -1;
        int gpio = -1;
        std::string action;
        std::string single;
        std::string doubleClick;
        std::string triple;
        std::string hold;
        bool observedPressed = false;
        bool stablePressed = false;
        bool haveSample = false;
        bool inverted = false;    // read pressed at start with invert_on_start: wired the other way round (a 1-0-1 button)
        bool heldAtStart = false; // read pressed at start without it: counted from its release
        std::string seenKey;      // section|base for Listen; gestures add their suffix
        std::string pressSuffix;  // "" for dN, "_press" for an encoder push
        bool deferPress = false;  // the push of an encoder with held turns: Press runs on release, when it did not turn
        bool pressPending = false;
        std::chrono::steady_clock::time_point observedChangedAt{};
        hardware::ButtonGesture gesture;
    };

    struct RuntimeSwitch {
        int index = -1;
        std::vector<int> lineIndexes;
        std::array<std::string, 3> positions;
        int observed = -2;        // -1: both pins of a three-way switch closed, no position
        int stable = -2;          // the position last applied; -2 before the first sample
        std::chrono::steady_clock::time_point observedChangedAt{};
    };

    struct RuntimeEncoder {
        int lineAIndex = -1;
        int lineBIndex = -1;
        std::string clockwise;
        std::string counterClockwise;
        bool invertDirection = false;
        int stepsPerEvent = 4;
        int lastState = -1;
        int accumulatedSteps = 0;
        int index = -1;
        std::string heldClockwise;
        std::string heldCounterClockwise;
        int pushButton = -1;      // its push in the buttons list, when it has held turns and a push pin
    };

    static Config loadConfig();
    void run();
    bool requestLines(const std::vector<int> &offsets, bool edges, int *lineFd, std::string *errorMessage) const;
    bool requestLinesFromChip(const std::string &chipPath,
                              const std::vector<int> &offsets,
                              bool edges,
                              int *lineFd,
                              std::string *errorMessage) const;
    bool readLineValues(int lineFd, size_t lineCount, uint64_t *bits) const;
    void closeFd(int *fd) const;
    bool emitAction(const std::string &action);
    void setLastError(const std::string &error);

    PressCallback actionCallback_;
    ActionCallback rotationCallback_;
    ActionCallback seenCallback_;
    Config config_;
    std::atomic<bool> running_{false};
    std::thread thread_;
    mutable std::mutex stateMutex_;
    std::string lastError_;
};

} // namespace apertar
