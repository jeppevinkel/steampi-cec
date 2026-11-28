//
// Created by jeppe on 09.10.2026.
//

#include "PowerStateMachine.h"

#include "Timers.h"

#include <utility>

PowerStateMachine::PowerStateMachine(CEC::ICECAdapter* adapter,
                                     const int wakeTimerFileDescriptor,
                                     const int unattendedAppTimerFileDescriptor,
                                     const int controllerOffTimerFileDescriptor,
                                     Logger& log,
                                     CloseRunningApp closeRunningApp,
                                     TurnOffController turnOffController)
    : adapter_(adapter),
      wakeTimerFileDescriptor_(wakeTimerFileDescriptor),
      unattendedAppTimerFileDescriptor_(unattendedAppTimerFileDescriptor),
      controllerOffTimerFileDescriptor_(controllerOffTimerFileDescriptor),
      log_(log),
      closeRunningApp_(std::move(closeRunningApp)),
      turnOffController_(std::move(turnOffController)) {}

void PowerStateMachine::startUp() {
    const auto tvPowerStatus = adapter_->GetDevicePowerStatus(CEC::CECDEVICE_TV);
    if (tvPowerStatus == CEC::CEC_POWER_STATUS_ON) {
        // Usually the TV is already showing us (we were restarted, or the Pi rebooted while the
        // TV stayed on our input). Taking the source makes sure the TV sends us remote keys.
        requestWake();
        return;
    }
    log_.log("TV power status at startup: {}; staying in standby until woken",
             adapter_->ToString(tvPowerStatus));
    armTimer(controllerOffTimerFileDescriptor_, CONTROLLER_OFF_AFTER_TV_STANDBY);
}

void PowerStateMachine::requestWake() {
    if (state_ == PowerState::Waking) return;

    // Must be read BEFORE PowerOnDevices: afterwards libcec reports 'in transition'.
    const auto tvPowerStatus = adapter_->GetDevicePowerStatus(CEC::CECDEVICE_TV);
    const bool tvAlreadyOn = tvPowerStatus == CEC::CEC_POWER_STATUS_ON;
    log_.log("TV power status before wake: {}", adapter_->ToString(tvPowerStatus));

    if (state_ == PowerState::Active) {
        // SetActiveSource also sends Image View On, so this covers a TV that lost power too.
        beginWaking(tvShowingOurInput_ ? "taking the source again" : "taking the TV back", tvAlreadyOn);
        onWakeTimerExpired();
        return;
    }

    beginWaking("from standby", tvAlreadyOn);
    if (tvAlreadyOn) {
        // SetActiveSource sends Image View On itself; no separate power-on needed.
        onWakeTimerExpired();
        return;
    }

    const bool poweredOn = adapter_->PowerOnDevices(CEC::CECDEVICE_TV);
    log_.log("Power on TV: {}", poweredOn ? "ok" : "FAILED");
    armTimer(wakeTimerFileDescriptor_, TV_BOOT_DELAY);
}

void PowerStateMachine::beginWaking(const char* reason, const bool tvAlreadyOn) {
    disarmTimer(controllerOffTimerFileDescriptor_);   // the controller is wanted again
    state_ = PowerState::Waking;
    activeSourceAttempts_ = 0;
    // A booting TV may miss our first messages, so retry. A TV that's already on hears the first.
    maximumActiveSourceAttempts_ = tvAlreadyOn ? 1 : MAXIMUM_ACTIVE_SOURCE_ATTEMPTS;
    activeSourceRetryDelay_ = tvAlreadyOn ? TV_ALREADY_ON_CONFIRMATION_WAIT : ACTIVE_SOURCE_RETRY_DELAY;
    log_.log("State: Waking ({})", reason);
}

void PowerStateMachine::requestStandby() {
    if (state_ != PowerState::Standby) enterStandby(/*sendStandbyToTv=*/true);
}

void PowerStateMachine::onWakeTimerExpired() {
    if (state_ != PowerState::Waking) return;

    if (activeSourceAttempts_ >= maximumActiveSourceAttempts_) {
        // No confirmation usually means the TV already shows us (it only confirms a switch).
        // A real switch away still arrives as SelectedOther and clears this again.
        log_.write("TV didn't confirm Active Source; assuming it shows us");
        markTvShowingUs();
        enterActive();
        return;
    }

    ++activeSourceAttempts_;
    const bool activeSourceSent = adapter_->SetActiveSource(CEC::CEC_DEVICE_TYPE_PLAYBACK_DEVICE);
    log_.log("Active Source attempt {}: sent={}", activeSourceAttempts_, activeSourceSent);

    // Retry (or give up) unless the TV confirms first.
    armTimer(wakeTimerFileDescriptor_, activeSourceRetryDelay_);
}

// The TV confirmed it shows us: anything counting down towards closing the app stops.
void PowerStateMachine::markTvShowingUs() {
    tvShowingOurInput_ = true;
    disarmTimer(unattendedAppTimerFileDescriptor_);
}

void PowerStateMachine::onCecEvent(const CecEvent event) {
    log_.log("Event: {}", cecEventName(event));

    switch (event) {
        case CecEvent::TvStandby:
            // The TV is already off: transition locally, don't send standby back.
            if (state_ != PowerState::Standby) enterStandby(/*sendStandbyToTv=*/false);
            break;

        case CecEvent::TvQueriedDeckStatus:
            // Our Samsung's confirmation that it accepted our Active Source.
            markTvShowingUs();
            if (state_ == PowerState::Waking) enterActive();
            break;

        case CecEvent::SelectedUs:
            // The TV picked our input: from its source menu, or on power-up if it was last on us.
            markTvShowingUs();
            if (state_ != PowerState::Active) enterActive();
            break;

        case CecEvent::RemoteHeldReturn:
            break;   // not about power: main.cpp handles it before it gets here

        case CecEvent::SelectedOther:
            // Ignored while Waking (the Samsung's boot noise). The tvShowingOurInput_ check makes
            // the duplicate events, and later switches between other inputs, not restart the countdown.
            if (state_ == PowerState::Active && tvShowingOurInput_) {
                tvShowingOurInput_ = false;
                log_.write("TV switched to another source; app grace period started");
                armTimer(unattendedAppTimerFileDescriptor_, APP_GRACE_AFTER_SOURCE_SWITCH);
                // TODO: updateBackgroundPlayback();
            }
            break;
    }
}

// Called for every controller button press while the daemon owns the controller.
// Returns true if the press was used for waking/taking over, false if it's navigation.
bool PowerStateMachine::onControllerButtonPressed(const bool isTakeOverButton) {
    if (state_ == PowerState::Waking) return true;   // swallow presses until the TV is ready

    const bool wantsTheTv = state_ == PowerState::Standby
                            || !tvShowingOurInput_
                            || isTakeOverButton;
    if (wantsTheTv) requestWake();
    return wantsTheTv;
}

void PowerStateMachine::enterActive() {
    disarmTimer(wakeTimerFileDescriptor_);
    disarmTimer(controllerOffTimerFileDescriptor_);
    state_ = PowerState::Active;
    log_.log("State: Active ({})", tvShowingOurInput_ ? "on screen" : "not confirmed");
    // TODO: updateBackgroundPlayback();
}

void PowerStateMachine::enterStandby(const bool sendStandbyToTv) {
    disarmTimer(wakeTimerFileDescriptor_);
    if (sendStandbyToTv) {
        // The user chose standby from the launcher: close everything right away.
        const bool standbySent = adapter_->StandbyDevices(CEC::CECDEVICE_TV);
        log_.log("Standby TV: {}", standbySent ? "ok" : "FAILED");
        disarmTimer(unattendedAppTimerFileDescriptor_);
        closeRunningApp_("standby was chosen");
    } else {
        // The TV turned itself off (remote, or its own auto power-off): the app may still be wanted.
        armTimer(unattendedAppTimerFileDescriptor_, APP_GRACE_AFTER_TV_STANDBY);
    }
    tvShowingOurInput_ = false;
    state_ = PowerState::Standby;
    log_.write("State: Standby");
    armTimer(controllerOffTimerFileDescriptor_, CONTROLLER_OFF_AFTER_TV_STANDBY);
    // TODO: updateBackgroundPlayback();
}

void PowerStateMachine::onControllerOffTimerExpired() {
    if (state_ != PowerState::Standby) return;   // woken in the same epoll batch
    log_.write("TV in standby for a minute: turning the controller off");
    if (turnOffController_) turnOffController_();
}

void PowerStateMachine::onUnattendedAppTimerExpired() {
    if (tvShowingOurInput_) return;   // they came back in the same epoll batch
    // Logged by whoever closes it; nothing happens (or is logged) if no app is running.
    // The controller returns to Navigation when the app has exited.
    closeRunningApp_("nobody watched it for its whole grace period");
}
