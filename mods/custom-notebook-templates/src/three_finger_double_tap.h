#pragma once

#include "passive_input.h"

#include <cstdint>

namespace cnt {
namespace notebook_gestures {

// The screen area a tap's centroid must fall in, as fractions of the target
// size. Fractions keep the recognizer independent of resolution and rotation.
struct TapRegion {
    double minX;
    double maxX;
    double minY;
    double maxY;
};

struct ThreeFingerDoubleTapConfig {
    // A tap is three contacts that all land and lift within this time.
    std::uint32_t maximumTapDurationMs;
    // Time from the end of the first tap to the start of the second.
    std::uint32_t maximumTapGapMs;
    // A finger that travels farther than this is a swipe, not a tap.
    double maximumFingerDriftPx;
    // The two taps must land in about the same place.
    double maximumCentroidShiftPx;
    TapRegion region;
};

// What the recognizer made of the most recent finished touch sequence. Read
// by the host for tracing; it never affects recognition.
enum class TapOutcome : std::uint8_t {
    None,
    WrongFingerCount,
    MovedOrTooLong,
    OutsideRegion,
    FirstTap,
    Paired,
};

struct TapReport {
    std::uint32_t serial;
    TapOutcome outcome;
    int fingers;
    double centroidX;
    double centroidY;
    std::uint32_t durationMs;
    // Time since the remembered first tap; zero when there was none.
    std::uint32_t gapMs;
};

ThreeFingerDoubleTapConfig threeFingerDoubleTapConfigForSpan(
    double spanPx,
    TapRegion const& region);

// Two quick three-finger taps inside one screen region. The Kobo's panel
// stops reporting fingers while the pen is in range, so a tap toggle is the
// only finger gesture that can change a pen mode.
//
// A double tap spans two touch sequences. reset() therefore keeps the first
// tap; only cancel() (pen contact, touch cancel, a new notebook) forgets it.
class ThreeFingerDoubleTapRecognizer final
    : public passive_input::GestureRecognizer {
public:
    ThreeFingerDoubleTapRecognizer(
        ThreeFingerDoubleTapConfig const& config,
        passive_input::GestureAction const& action,
        int priority = 90);

    passive_input::GestureAction observe(
        passive_input::TouchFrame const& frame) override;
    void reset() override;
    void cancel() override;
    int priority() const override;

    void setConfig(ThreeFingerDoubleTapConfig const& config);
    bool hasPendingTap() const;
    TapReport const& lastReport() const;

private:
    struct Finger {
        int id;
        double startX;
        double startY;
    };

    bool trackContacts(passive_input::TouchFrame const& frame);
    bool insideRegion(
        passive_input::TouchFrame const& frame,
        double x,
        double y) const;

    ThreeFingerDoubleTapConfig config_;
    passive_input::GestureAction action_;
    int priority_;

    // Current touch sequence.
    bool sequenceOpen_;
    bool sequenceRejected_;
    std::uint32_t sequenceStartedMs_;
    Finger fingers_[3];
    int fingerCount_;

    // The first tap, kept between sequences.
    bool pendingTap_;
    std::uint32_t pendingTapEndedMs_;
    double pendingTapX_;
    double pendingTapY_;

    TapReport report_;
};

} // namespace notebook_gestures
} // namespace cnt
