#include "three_finger_double_tap.h"

#include <cstdlib>
#include <iostream>
#include <vector>

using cnt::notebook_gestures::TapOutcome;
using cnt::notebook_gestures::TapRegion;
using cnt::notebook_gestures::ThreeFingerDoubleTapConfig;
using cnt::notebook_gestures::ThreeFingerDoubleTapRecognizer;
using cnt::notebook_gestures::threeFingerDoubleTapConfigForSpan;
using cnt::passive_input::GestureAction;
using cnt::passive_input::TouchFrame;
using cnt::passive_input::TouchFramePhase;
using cnt::passive_input::TouchPoint;
using cnt::passive_input::TouchPointState;

namespace {

std::uint32_t const kToggle = 77;
double const kWidth = 1404.0;
double const kHeight = 1872.0;

void require(bool condition, char const* message) {
    if (condition)
        return;
    std::cerr << "three-finger double-tap test failed: " << message << '\n';
    std::exit(1);
}

ThreeFingerDoubleTapRecognizer makeRecognizer() {
    TapRegion const lowerLeft = { 0.0, 0.40, 0.55, 1.0 };
    GestureAction const action = { kToggle };
    return ThreeFingerDoubleTapRecognizer(
        threeFingerDoubleTapConfigForSpan(kWidth, lowerLeft), action);
}

struct Contact {
    int id;
    double x;
    double y;
};

// Three fingers in a column along the left edge, as measured on the device.
std::vector<Contact> column(double x = 170.0, double y = 1400.0) {
    return { { 1, x - 60.0, y - 220.0 }, { 2, x, y }, { 3, x + 60.0, y + 220.0 } };
}

GestureAction send(
        ThreeFingerDoubleTapRecognizer& recognizer,
        TouchFramePhase phase,
        std::uint32_t timestampMs,
        std::uint32_t sequenceStartMs,
        std::vector<Contact> const& contacts,
        bool active,
        double driftX = 0.0) {
    TouchFrame frame;
    frame.phase = phase;
    frame.timestampMs = timestampMs;
    frame.sequenceElapsedMs = timestampMs - sequenceStartMs;
    frame.targetWidth = kWidth;
    frame.targetHeight = kHeight;
    for (Contact const& contact : contacts) {
        TouchPoint point;
        point.id = contact.id;
        point.state = active
            ? TouchPointState::Moved : TouchPointState::Released;
        point.startX = contact.x;
        point.startY = contact.y;
        point.x = contact.x + driftX;
        point.y = contact.y;
        point.previousX = point.x;
        point.previousY = point.y;
        frame.points.push_back(point);
    }
    return recognizer.observe(frame);
}

// One complete touch sequence: fingers land one frame apart, rest, then lift
// together. The router resets recognizers when a sequence ends.
GestureAction tap(
        ThreeFingerDoubleTapRecognizer& recognizer,
        std::uint32_t startMs,
        std::vector<Contact> const& contacts,
        std::uint32_t durationMs = 120,
        double driftX = 0.0) {
    std::vector<Contact> landed;
    std::uint32_t now = startMs;
    for (std::size_t i = 0; i < contacts.size(); ++i) {
        landed.push_back(contacts[i]);
        GestureAction const early = send(
            recognizer,
            i == 0 ? TouchFramePhase::Begin : TouchFramePhase::Update,
            now, startMs, landed, true);
        require(early.id == 0, "action emitted while fingers are down");
        now += 12;
    }
    send(recognizer, TouchFramePhase::Update,
        startMs + durationMs / 2, startMs, contacts, true, driftX);
    GestureAction const result = send(
        recognizer, TouchFramePhase::End,
        startMs + durationMs, startMs, contacts, false, driftX);
    recognizer.reset();
    return result;
}

void testDoubleTapToggles() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    require(tap(recognizer, 1000, column()).id == 0, "first tap fired");
    require(recognizer.hasPendingTap(), "first tap was not remembered");
    require(tap(recognizer, 1300, column(180.0, 1390.0)).id == kToggle,
        "second tap did not fire");
    require(!recognizer.hasPendingTap(), "pair was not consumed");
}

void testTripleTapTogglesOnce() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    tap(recognizer, 1000, column());
    require(tap(recognizer, 1300, column()).id == kToggle, "pair missed");
    require(tap(recognizer, 1600, column()).id == 0,
        "third tap toggled again");
    require(tap(recognizer, 1900, column()).id == kToggle,
        "fourth tap did not complete a new pair");
}

void testSlowSecondTapStartsOver() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    tap(recognizer, 1000, column());
    // First tap ends at 1120; 1700 is 580 ms later.
    require(tap(recognizer, 1700, column()).id == 0, "slow pair fired");
    require(recognizer.hasPendingTap(), "slow tap was not kept as first");
    require(tap(recognizer, 2000, column()).id == kToggle,
        "pair after a slow tap missed");
}

void testWrongFingerCountClearsPending() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    std::vector<Contact> two = column();
    two.pop_back();
    require(tap(recognizer, 1000, two).id == 0, "two fingers fired");
    require(!recognizer.hasPendingTap(), "two fingers counted as a tap");

    tap(recognizer, 2000, column());
    require(tap(recognizer, 2300, two).id == 0, "three then two fired");
    require(!recognizer.hasPendingTap(), "noise kept the first tap");

    std::vector<Contact> four = column();
    four.push_back({ 4, 300.0, 1500.0 });
    tap(recognizer, 3000, column());
    require(tap(recognizer, 3300, four).id == 0, "four fingers fired");
}

void testOutsideRegionIsIgnored() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    require(tap(recognizer, 1000, column(1200.0, 1400.0)).id == 0,
        "right side counted");
    require(tap(recognizer, 1300, column(1200.0, 1400.0)).id == 0,
        "right-side pair fired");
    require(tap(recognizer, 2000, column(170.0, 500.0)).id == 0,
        "upper left counted");
    require(tap(recognizer, 2300, column(170.0, 500.0)).id == 0,
        "upper-left pair fired");
}

void testHoldAndSwipeAreNotTaps() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    tap(recognizer, 1000, column());
    require(tap(recognizer, 1300, column(), 900).id == 0, "hold fired");
    require(!recognizer.hasPendingTap(), "hold kept the first tap");

    tap(recognizer, 3000, column());
    require(tap(recognizer, 3300, column(), 120, 200.0).id == 0,
        "swipe fired");
}

void testTapsFarApartDoNotPair() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    tap(recognizer, 1000, column(150.0, 1100.0));
    require(tap(recognizer, 1300, column(150.0, 1600.0)).id == 0,
        "taps in different places paired");
    require(recognizer.hasPendingTap(), "moved tap was not kept as first");
}

void testCancelForgetsFirstTap() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    tap(recognizer, 1000, column());
    // Pen contact, touch cancel or a new notebook between the taps.
    recognizer.cancel();
    require(!recognizer.hasPendingTap(), "cancel kept the first tap");
    require(tap(recognizer, 1300, column()).id == 0,
        "pair fired across a cancel");
}

void testStalledClockFailsClosed() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    // A platform that reports no usable timestamps must never pair taps.
    require(tap(recognizer, 0, column(), 0).id == 0, "first fired");
    require(tap(recognizer, 0, column(), 0).id == 0,
        "pair fired without a clock");
}

void testTimestampWrap() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    std::uint32_t const nearWrap = 0xffffff00u;
    tap(recognizer, nearWrap, column());
    require(tap(recognizer, nearWrap + 300, column()).id == kToggle,
        "pair across timestamp wrap missed");
}

void testReportDescribesEachSequence() {
    ThreeFingerDoubleTapRecognizer recognizer = makeRecognizer();
    tap(recognizer, 1000, column());
    require(recognizer.lastReport().outcome == TapOutcome::FirstTap,
        "first tap not reported");
    require(recognizer.lastReport().fingers == 3, "finger count wrong");
    require(recognizer.lastReport().centroidX == 170.0
            && recognizer.lastReport().centroidY == 1400.0,
        "centroid wrong");
    tap(recognizer, 1300, column());
    require(recognizer.lastReport().outcome == TapOutcome::Paired,
        "pair not reported");
    require(recognizer.lastReport().gapMs == 180, "gap wrong");

    tap(recognizer, 3000, column(1200.0, 1400.0));
    require(recognizer.lastReport().outcome == TapOutcome::OutsideRegion,
        "outside tap not reported");
    tap(recognizer, 4000, column(), 900);
    require(recognizer.lastReport().outcome == TapOutcome::MovedOrTooLong,
        "hold not reported");
    std::vector<Contact> two = column();
    two.pop_back();
    std::uint32_t const before = recognizer.lastReport().serial;
    tap(recognizer, 6000, two);
    require(recognizer.lastReport().outcome == TapOutcome::WrongFingerCount,
        "two fingers not reported");
    require(recognizer.lastReport().serial == before + 1,
        "serial did not advance");
}

} // namespace

int main() {
    testDoubleTapToggles();
    testTripleTapTogglesOnce();
    testSlowSecondTapStartsOver();
    testWrongFingerCountClearsPending();
    testOutsideRegionIsIgnored();
    testHoldAndSwipeAreNotTaps();
    testTapsFarApartDoNotPair();
    testCancelForgetsFirstTap();
    testStalledClockFailsClosed();
    testTimestampWrap();
    testReportDescribesEachSequence();
    std::cout << "three-finger double-tap tests passed\n";
    return 0;
}
