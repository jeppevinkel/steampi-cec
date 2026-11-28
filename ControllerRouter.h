//
// Created by jeppe on 09.10.2026.
//

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <linux/input-event-codes.h>

#include "ControllerMode.h"
#include "FileDescriptor.h"
#include "Logger.h"
#include "PowerStateMachine.h"
#include "SteamControllerDecoder.h"
#include "VirtualKeyboard.h"

// Routes controller reports according to the current ControllerMode:
// - Navigation: waking or taking over the TV through the power state machine, or key taps on
//   the virtual keyboard, with key repeat for directions.
// - Released: the app reads the controller itself. Presses still bring the TV back if it's off
//   or showing another input.
class ControllerRouter {
public:
    // Things the router can't do itself. Both only happen in Navigation mode: in Released mode
    // the app handles the buttons (Steam Link has its own Steam + Y).
    struct Callbacks {
        std::function<void()> backHeld;          // B held, like Return held on the TV remote
        std::function<void()> turnOffRequested;  // Steam + Y, like in Steam
    };

    // virtualKeyboard may be null (uinput unavailable): waking still works, keys are skipped.
    // Throws std::system_error if a timer can't be created.
    ControllerRouter(int epollFileDescriptor, PowerStateMachine& powerStateMachine,
                     VirtualKeyboard* virtualKeyboard, Logger& log, Callbacks callbacks);

    void onReport(std::span<const uint8_t> report);

    // Returns true if the file descriptor was one of the router's timers (and was handled).
    bool handleReadyFileDescriptor(int readyFileDescriptor);

    void setMode(ControllerMode mode);
    [[nodiscard]] ControllerMode mode() const { return mode_; }

    // Call after turning the controller off. The puck sends one more report ~0.5 s later, which
    // would otherwise look like the controller turning on again (and wake the TV).
    void onControllerTurnedOff();

    // The key B sends: Backspace for Flex Launcher; a running app may want another one.
    void setBackKeyCode(int linuxKeyCode) { backKeyCode_ = linuxKeyCode; }

private:
    [[nodiscard]] int linuxKeyForControllerButton(ControllerButton button) const;
    void onNavigationButtonPressed(ControllerButton button);
    void startRepeating(ControllerButton button, int linuxKeyCode);
    void stopRepeating();
    void cancelBackHold();
    void onSteamButtonReleased();

    PowerStateMachine& powerStateMachine_;
    VirtualKeyboard* virtualKeyboard_;
    Logger& log_;
    ControllerMode mode_ = ControllerMode::Navigation;
    SteamControllerDecoder decoder_;
    FileDescriptor repeatTimerFileDescriptor_;
    Callbacks callbacks_;
    FileDescriptor backHoldTimerFileDescriptor_;
    bool isTimingBackHold_ = false;
    // The Steam button acts when let go, so it can also be held for Steam + Y.
    bool isSteamButtonHeld_ = false;
    std::chrono::steady_clock::time_point ignoreReportsUntil_{};
    bool wasSteamButtonCombined_ = false;
    std::optional<ControllerButton> repeatingButton_;
    int repeatingKeyCode_ = 0;
    int backKeyCode_ = KEY_BACKSPACE;
    bool hasReceivedReport_ = false;
    std::chrono::steady_clock::time_point lastReportTime_;
};
