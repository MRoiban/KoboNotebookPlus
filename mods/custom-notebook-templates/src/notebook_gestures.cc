#include "notebook_gestures.h"

#include "firmware_api.h"
#include "notebook_widget.h"
#include "passive_input_router.h"
#include "plugin_runtime.h"
#include "settings.h"
#include "three_finger_double_tap.h"
#include "three_finger_swipe.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QWidget>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace cnt {
namespace notebook_gestures {
namespace {

enum NotebookGestureActionId {
    NoNotebookGestureAction = 0,
    UndoNotebookGestureAction = 1,
    RedoNotebookGestureAction = 2,
    ToggleLassoNotebookGestureAction = 3,
    FlipEraserTypeNotebookGestureAction = 4,
};

// IInkTool value for the lasso (IInkToolBar::onLassoButtonTapped compares and
// emits 8; IInkNotePadWidget::setActiveTool routes 8 to setLassoTool).
int const kLassoTool = 8;

// Lower-left part of the page, where the resting hand's fingers land. The
// centroid of the three contacts is tested, so the fingers themselves may
// spread beyond it.
TapRegion const kLassoToggleRegion = { 0.0, 0.40, 0.55, 1.0 };
// Upper-left part of the page: flips the eraser type.
TapRegion const kEraserTypeRegion = { 0.0, 0.40, 0.0, 0.45 };

// IInkTool values of the two erasers (the eraser menu offers exactly {1, 2}).
enum EraserTool {
    ObjectEraserTool = 1,
    BrushEraserTool = 2,
};

// The eraser type the pen's eraser end will use. setEraserTool stores it at
// IInkNotePadWidget+0xb8 (ELF 0x608e0) and stylusTouchBegin reads it back
// (ELF 0x62444); libiinknote is identical on both supported firmwares.
int savedEraserTool(QWidget const* notebook) {
    return *reinterpret_cast<int const*>(
        reinterpret_cast<char const*>(notebook) + 0xb8);
}

// Emits the toolbar's toolUpdated(IInkTool) signal, which is what the stock
// pen and eraser menus do when a tool is picked.
char const* tapOutcomeName(TapOutcome outcome) {
    switch (outcome) {
    case TapOutcome::WrongFingerCount: return "finger-count";
    case TapOutcome::MovedOrTooLong: return "moved-or-long";
    case TapOutcome::OutsideRegion: return "outside";
    case TapOutcome::FirstTap: return "first";
    case TapOutcome::Paired: return "paired";
    case TapOutcome::None: break;
    }
    return "none";
}

bool emitToolUpdated(QObject* toolBar, int tool) {
    if (toolBar->metaObject()->indexOfSignal("toolUpdated(IInkTool)") < 0)
        return false;
    return QMetaObject::invokeMethod(
        toolBar,
        "toolUpdated",
        Qt::DirectConnection,
        QGenericArgument("IInkTool", &tool));
}

// The stock toolbar that belongs to this notebook's window. Fails closed
// unless exactly one exists.
QObject* findNotebookToolBar(QWidget* notebook) {
    QWidget* const window = notebook ? notebook->window() : nullptr;
    if (!window)
        return nullptr;
    QObject* found = nullptr;
    QList<QWidget*> const widgets = window->findChildren<QWidget*>();
    for (int i = 0; i < widgets.size(); ++i) {
        QWidget* const widget = widgets.at(i);
        if (!widget || !widget->metaObject()
                || std::strcmp(
                    widget->metaObject()->className(), "IInkToolBar") != 0) {
            continue;
        }
        if (found)
            return nullptr;
        found = widget;
    }
    return found;
}

// Runs one of the toolbar's own button slots, exactly as a tap on that button
// would, so the toolbar, the note pad and Kobo's settings stay in step.
bool invokeToolBarSlot(QObject* toolBar, char const* slot) {
    QByteArray const signature = QByteArray(slot) + "()";
    if (toolBar->metaObject()->indexOfMethod(signature.constData()) < 0)
        return false;
    return QMetaObject::invokeMethod(toolBar, slot, Qt::DirectConnection);
}

double notebookSpan(QWidget const* notebook) {
    if (!notebook)
        return 1404.0;
    int const width = notebook->width();
    int const height = notebook->height();
    int const span = std::min(width, height);
    return span > 0 ? static_cast<double>(span) : 1404.0;
}

class NotebookGestureRouter final
    : public passive_input::PassiveInputRouter {
public:
    NotebookGestureRouter(
            FirmwareApi& api,
            RuntimeState& state,
            QObject* parent)
        : PassiveInputRouter(parent),
          api_(api),
          state_(state),
          horizontalThreeFingerSwipe_(
              threeFingerSwipeConfigForSpan(1404.0),
              passive_input::GestureAction{
                  static_cast<std::uint32_t>(
                      UndoNotebookGestureAction) },
              passive_input::GestureAction{
                  static_cast<std::uint32_t>(
                      RedoNotebookGestureAction) }),
          lassoToggleDoubleTap_(
              threeFingerDoubleTapConfigForSpan(1404.0, kLassoToggleRegion),
              passive_input::GestureAction{
                  static_cast<std::uint32_t>(
                      ToggleLassoNotebookGestureAction) }),
          eraserTypeDoubleTap_(
              threeFingerDoubleTapConfigForSpan(1404.0, kEraserTypeRegion),
              passive_input::GestureAction{
                  static_cast<std::uint32_t>(
                      FlipEraserTypeNotebookGestureAction) }),
          tracedTapSerial_(0) {
        gestures().registerRecognizer(horizontalThreeFingerSwipe_);
        gestures().registerRecognizer(lassoToggleDoubleTap_);
        gestures().registerRecognizer(eraserTypeDoubleTap_);
    }

    void setNotebook(QWidget* notebook) {
        // renderVolume can replace the editor/control behind the same widget.
        // Treat every completed render as a new lifecycle epoch.
        rebindTarget(notebook);
        state_.activeNotebook = notebook;
    }

protected:
    void prepareTouchSequence(QWidget* notebook) override {
        traceLastMultiFingerSequence(notebook);
        ThreeFingerSwipeConfig const config =
            threeFingerSwipeConfigForSpan(notebookSpan(notebook));
        horizontalThreeFingerSwipe_.setConfig(config);
        lassoToggleDoubleTap_.setConfig(threeFingerDoubleTapConfigForSpan(
            notebookSpan(notebook), kLassoToggleRegion));
        eraserTypeDoubleTap_.setConfig(threeFingerDoubleTapConfigForSpan(
            notebookSpan(notebook), kEraserTypeRegion));
    }

    void dispatchAction(
            QWidget* notebook,
            passive_input::GestureAction const& action) override {
        if (!state_.actionsReady
                || !notebook
                || notebook != state_.activeNotebook.data()
                || !notebook->isVisible()
                || !notebook->isEnabled()
                || !notebook_widget::isNotebookWidget(notebook)
                || !notebook_widget::notePadEditor(notebook)
                || !notebook_widget::notePadEditorControl(notebook)) {
            return;
        }

        try {
            QElapsedTimer actionTimer;
            actionTimer.start();
            if (action.id == static_cast<std::uint32_t>(
                    UndoNotebookGestureAction)
                    && api_.notePadUndo) {
                trace("notebook-gesture: undo dispatch begin");
                api_.notePadUndo(notebook);
                trace(QLatin1String(
                    "notebook-gesture: undo dispatch complete ms=")
                    + QString::number(actionTimer.elapsed()));
            } else if (action.id == static_cast<std::uint32_t>(
                    RedoNotebookGestureAction)
                    && api_.notePadRedo) {
                trace("notebook-gesture: redo dispatch begin");
                api_.notePadRedo(notebook);
                trace(QLatin1String(
                    "notebook-gesture: redo dispatch complete ms=")
                    + QString::number(actionTimer.elapsed()));
            } else if (action.id == static_cast<std::uint32_t>(
                    ToggleLassoNotebookGestureAction)) {
                toggleLasso(notebook);
            } else if (action.id == static_cast<std::uint32_t>(
                    FlipEraserTypeNotebookGestureAction)) {
                flipEraserType(notebook);
            }
        } catch (...) {
            trace("notebook-gesture: action threw");
        }
    }

private:
    // Lasso on, or back to the pen that was in use before it. Every step
    // that cannot be verified leaves the current tool untouched.
    void toggleLasso(QWidget* notebook) {
        if (!api_.notePadActiveTool) {
            trace("notebook-gesture: lasso toggle skipped, no active-tool API");
            return;
        }
        QObject* const toolBar = findNotebookToolBar(notebook);
        if (!toolBar) {
            trace("notebook-gesture: lasso toggle skipped, toolbar not found");
            return;
        }
        // Notebooks in the older format hide the lasso button; they have no
        // lasso to switch to.
        QWidget* const lassoButton =
            toolBar->findChild<QWidget*>(QLatin1String("lasso"));
        if (!lassoButton || lassoButton->isHidden()) {
            trace("notebook-gesture: lasso toggle skipped, no lasso button");
            return;
        }

        int const tool = api_.notePadActiveTool(notebook);
        // The pen slot opens the pen menu when a pen is already active, so it
        // is only used to leave the lasso.
        char const* const slot = tool == kLassoTool
            ? "onPenButtonTapped"
            : "onLassoButtonTapped";
        bool const invoked = invokeToolBarSlot(toolBar, slot);
        trace(QLatin1String("notebook-gesture: lasso toggle tool=")
            + QString::number(tool)
            + QLatin1String(" slot=")
            + QLatin1String(slot)
            + QLatin1String(invoked ? " invoked" : " unavailable"));
    }

    // One line per finished multi-finger sequence, written when the next
    // touch begins, so a gesture that did not fire can be diagnosed from the
    // status file. Single-finger sequences (page turns) are not logged.
    void traceLastMultiFingerSequence(QWidget* notebook) {
        TapReport const& lasso = lassoToggleDoubleTap_.lastReport();
        if (lasso.serial == tracedTapSerial_)
            return;
        tracedTapSerial_ = lasso.serial;
        if (lasso.fingers < 2)
            return;
        TapReport const& eraser = eraserTypeDoubleTap_.lastReport();
        trace(QLatin1String("notebook-gesture: touch fingers=")
            + QString::number(lasso.fingers)
            + QLatin1String(" x=")
            + QString::number(static_cast<int>(lasso.centroidX))
            + QLatin1String(" y=")
            + QString::number(static_cast<int>(lasso.centroidY))
            + QLatin1String(" page=")
            + QString::number(notebook ? notebook->width() : 0)
            + QLatin1String("x")
            + QString::number(notebook ? notebook->height() : 0)
            + QLatin1String(" ms=")
            + QString::number(lasso.durationMs)
            + QLatin1String(" gap=")
            + QString::number(lasso.gapMs)
            + QLatin1String(" lasso=")
            + QLatin1String(tapOutcomeName(lasso.outcome))
            + QLatin1String(" eraser=")
            + QLatin1String(tapOutcomeName(eraser.outcome)));
    }

    // Object eraser <-> brush eraser for the pen's eraser end. Stock Kobo
    // can only change the eraser type by selecting that eraser, so this
    // selects the other eraser and then reselects the tool that was active.
    void flipEraserType(QWidget* notebook) {
        if (!api_.notePadActiveTool) {
            trace("notebook-gesture: eraser flip skipped, no active-tool API");
            return;
        }
        QObject* const toolBar = findNotebookToolBar(notebook);
        if (!toolBar) {
            trace("notebook-gesture: eraser flip skipped, toolbar not found");
            return;
        }
        int const previousTool = api_.notePadActiveTool(notebook);
        int const savedEraser = savedEraserTool(notebook);
        if (savedEraser != ObjectEraserTool && savedEraser != BrushEraserTool) {
            trace(QLatin1String(
                "notebook-gesture: eraser flip skipped, saved eraser=")
                + QString::number(savedEraser));
            return;
        }
        int const otherEraser = savedEraser == ObjectEraserTool
            ? BrushEraserTool : ObjectEraserTool;
        if (!emitToolUpdated(toolBar, otherEraser)) {
            trace("notebook-gesture: eraser flip skipped, no toolUpdated");
            return;
        }
        bool const wasErasing = previousTool == ObjectEraserTool
            || previousTool == BrushEraserTool;
        // Only go back if the eraser really became active; otherwise leave
        // whatever stock did alone.
        bool restored = false;
        if (!wasErasing
                && api_.notePadActiveTool(notebook) == otherEraser) {
            restored = emitToolUpdated(toolBar, previousTool);
        }
        trace(QLatin1String("notebook-gesture: eraser flip ")
            + QString::number(savedEraser)
            + QLatin1String("->")
            + QString::number(savedEraserTool(notebook))
            + QLatin1String(" previous-tool=")
            + QString::number(previousTool)
            + QLatin1String(restored ? " restored" : " kept")
            + QLatin1String(" active-tool=")
            + QString::number(api_.notePadActiveTool(notebook)));
    }

    FirmwareApi& api_;
    RuntimeState& state_;
    ThreeFingerSwipeRecognizer horizontalThreeFingerSwipe_;
    ThreeFingerDoubleTapRecognizer lassoToggleDoubleTap_;
    ThreeFingerDoubleTapRecognizer eraserTypeDoubleTap_;
    std::uint32_t tracedTapSerial_;
};

} // namespace

void invalidateNotebookWidget(
        RuntimeState& state,
        QWidget*) {
    NotebookGestureRouter* const router =
        static_cast<NotebookGestureRouter*>(state.observer.data());
    if (router)
        router->setNotebook(nullptr);
    else
        state.activeNotebook.clear();
}

void observeNotebookWidget(
        FirmwareApi& api,
        RuntimeState& state,
        QWidget* widget) {
    if (!state.actionsReady
            || !widget
            || !notebook_widget::isNotebookWidget(widget)) {
        return;
    }

    QCoreApplication* const application = QCoreApplication::instance();
    if (!application)
        return;

    if (!state.observer) {
        NotebookGestureRouter* const router =
            new NotebookGestureRouter(api, state, application);
        application->installEventFilter(router);
        state.observer = router;
        trace("notebook-gesture: passive input router installed");
    }

    NotebookGestureRouter* const router =
        static_cast<NotebookGestureRouter*>(state.observer.data());
    router->setNotebook(widget);
}

} // namespace notebook_gestures
} // namespace cnt
