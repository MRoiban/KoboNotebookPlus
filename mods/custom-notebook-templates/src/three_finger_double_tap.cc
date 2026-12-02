#include "three_finger_double_tap.h"

#include <cmath>

namespace cnt {
namespace notebook_gestures {

ThreeFingerDoubleTapConfig threeFingerDoubleTapConfigForSpan(
        double spanPx,
        TapRegion const& region) {
    double const span = spanPx > 0.0 ? spanPx : 1404.0;
    // Measured on the Elipsa 2E (ten natural double taps, 2026-11-30): each
    // tap lasts 60-110 ms, the gap between taps is 70-130 ms, and the two
    // taps land within about 30 px of each other. The limits leave roughly
    // twice that much room.
    ThreeFingerDoubleTapConfig config;
    config.maximumTapDurationMs = 250;
    config.maximumTapGapMs = 350;
    config.maximumFingerDriftPx = span * 0.045;
    config.maximumCentroidShiftPx = span * 0.15;
    config.region = region;
    return config;
}

ThreeFingerDoubleTapRecognizer::ThreeFingerDoubleTapRecognizer(
        ThreeFingerDoubleTapConfig const& config,
        passive_input::GestureAction const& action,
        int priority)
    : config_(config),
      action_(action),
      priority_(priority),
      sequenceOpen_(false),
      sequenceRejected_(false),
      sequenceStartedMs_(0),
      fingers_(),
      fingerCount_(0),
      pendingTap_(false),
      pendingTapEndedMs_(0),
      pendingTapX_(0.0),
      pendingTapY_(0.0),
      report_() {}

void ThreeFingerDoubleTapRecognizer::reset() {
    sequenceOpen_ = false;
    sequenceRejected_ = false;
    sequenceStartedMs_ = 0;
    fingerCount_ = 0;
}

void ThreeFingerDoubleTapRecognizer::cancel() {
    reset();
    pendingTap_ = false;
}

int ThreeFingerDoubleTapRecognizer::priority() const {
    return priority_;
}

void ThreeFingerDoubleTapRecognizer::setConfig(
        ThreeFingerDoubleTapConfig const& config) {
    config_ = config;
}

bool ThreeFingerDoubleTapRecognizer::hasPendingTap() const {
    return pendingTap_;
}

TapReport const& ThreeFingerDoubleTapRecognizer::lastReport() const {
    return report_;
}

bool ThreeFingerDoubleTapRecognizer::trackContacts(
        passive_input::TouchFrame const& frame) {
    for (passive_input::TouchPoint const& point : frame.points) {
        int known = -1;
        for (int i = 0; i < fingerCount_; ++i) {
            if (fingers_[i].id == point.id)
                known = i;
        }
        if (known < 0) {
            if (fingerCount_ == 3)
                return false;
            fingers_[fingerCount_].id = point.id;
            fingers_[fingerCount_].startX = point.startX;
            fingers_[fingerCount_].startY = point.startY;
            known = fingerCount_++;
        }
        double const dx = point.x - fingers_[known].startX;
        double const dy = point.y - fingers_[known].startY;
        if (std::sqrt(dx * dx + dy * dy) > config_.maximumFingerDriftPx)
            return false;
    }
    return true;
}

bool ThreeFingerDoubleTapRecognizer::insideRegion(
        passive_input::TouchFrame const& frame,
        double x,
        double y) const {
    if (frame.targetWidth <= 0.0 || frame.targetHeight <= 0.0)
        return false;
    double const relativeX = x / frame.targetWidth;
    double const relativeY = y / frame.targetHeight;
    return relativeX >= config_.region.minX
        && relativeX <= config_.region.maxX
        && relativeY >= config_.region.minY
        && relativeY <= config_.region.maxY;
}

passive_input::GestureAction ThreeFingerDoubleTapRecognizer::observe(
        passive_input::TouchFrame const& frame) {
    passive_input::GestureAction const none = { 0 };

    if (frame.phase == passive_input::TouchFramePhase::Begin) {
        reset();
        sequenceOpen_ = true;
        sequenceStartedMs_ = frame.timestampMs;
    }
    if (!sequenceOpen_)
        return none;

    if (!sequenceRejected_) {
        if (frame.sequenceElapsedMs > config_.maximumTapDurationMs
                || !trackContacts(frame)) {
            sequenceRejected_ = true;
        }
    }

    if (frame.activePointCount() != 0)
        return none;

    // Every finger is up: the sequence is either one tap or noise.
    double tapX = 0.0;
    double tapY = 0.0;
    for (int i = 0; i < fingerCount_; ++i) {
        tapX += fingers_[i].startX / fingerCount_;
        tapY += fingers_[i].startY / fingerCount_;
    }
    std::uint32_t const startedMs = sequenceStartedMs_;
    std::uint32_t const gapMs =
        pendingTap_ ? startedMs - pendingTapEndedMs_ : 0;

    ++report_.serial;
    report_.fingers = fingerCount_;
    report_.centroidX = tapX;
    report_.centroidY = tapY;
    report_.durationMs = frame.sequenceElapsedMs;
    report_.gapMs = gapMs;
    if (fingerCount_ != 3)
        report_.outcome = TapOutcome::WrongFingerCount;
    else if (sequenceRejected_)
        report_.outcome = TapOutcome::MovedOrTooLong;
    else if (!insideRegion(frame, tapX, tapY))
        report_.outcome = TapOutcome::OutsideRegion;
    else
        report_.outcome = TapOutcome::FirstTap;

    bool const tap = report_.outcome == TapOutcome::FirstTap;
    reset();
    if (!tap) {
        pendingTap_ = false;
        return none;
    }

    if (pendingTap_) {
        // Unsigned subtraction survives timestamp wrap. A zero gap means the
        // platform clock did not advance, so the pair cannot be trusted.
        double const dx = tapX - pendingTapX_;
        double const dy = tapY - pendingTapY_;
        bool const paired = gapMs != 0
            && gapMs <= config_.maximumTapGapMs
            && std::sqrt(dx * dx + dy * dy)
                <= config_.maximumCentroidShiftPx;
        if (paired) {
            // Forget both taps so a third tap starts a new pair.
            pendingTap_ = false;
            report_.outcome = TapOutcome::Paired;
            return action_;
        }
    }

    pendingTap_ = true;
    pendingTapEndedMs_ = frame.timestampMs;
    pendingTapX_ = tapX;
    pendingTapY_ = tapY;
    return none;
}

} // namespace notebook_gestures
} // namespace cnt
