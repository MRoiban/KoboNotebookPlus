#pragma once

#include "abi_types.h"

#include <QJsonObject>
#include <QPoint>
#include <QString>

#include <vector>

class QObject;
class QWidget;
struct FirmwareApi;

namespace cnt {
namespace agent_content {

// One flag per request, so a request whose pinned symbols do not match stays
// off without taking the others with it.
struct Capabilities {
    bool readStrokes;
    bool exportText;
    bool noteMenu;
    bool close;
    bool clearPage;
    bool deletePage;
    Capabilities()
        : readStrokes(false), exportText(false), noteMenu(false),
          close(false), clearPage(false), deletePage(false) {}
};

// Page content and notebook-level requests for the agent bridge that go
// straight to pinned firmware entry points instead of touches: reading the
// page's strokes and recognised text, the toolbar, closing the notebook, and
// (only on an explicit, confirmed request, after a notebook backup) clearing
// or deleting the showing page.
class Engine {
public:
    Engine();
    void resolve(FirmwareApi const& api, void* iinkHandle, void* iinknoteHandle);
    Capabilities capabilities() const;

    // {"op":"read","what":"strokes","detail":N,"box":[x,y,w,h]}
    // Every stroke of the showing page (all layers) in screen pixels: its
    // bounding box, its sample count, and up to `detail` evenly spaced points.
    bool readStrokes(
        FirmwareApi& api,
        QWidget* notebook,
        QPoint const& pageOrigin,
        int strokeCount,
        QJsonObject const& request,
        QJsonObject* response,
        QString* errorCode,
        QString* errorDetail) const;

    // First and last sample of every stroke in model units (x0,y0,x1,y1 per
    // stroke). False when any stroke cannot be read.
    bool strokeAnchors(
        FirmwareApi& api,
        QWidget* notebook,
        int strokeCount,
        std::vector<float>* anchors) const;

    // {"op":"read","what":"text"|"jiix","strokes":false}
    // The engine's own export of the showing page, as a string.
    bool exportText(
        FirmwareApi& api,
        QWidget* notebook,
        QJsonObject const& request,
        QJsonObject* response,
        QString* errorCode,
        QString* errorDetail) const;

    // Shows or hides the notebook's toolbar and page scrubber.
    bool setNoteMenu(QWidget* notebook, bool visible, QString* errorDetail) const;

    // Saves, then asks Nickel to leave the notebook exactly as its Back
    // button does. The pop runs from the event loop after the reply is sent;
    // `owner` parents the one-shot timer.
    bool close(
        FirmwareApi& api,
        QWidget* notebook,
        QObject* owner,
        QString* errorDetail) const;

    // Destructive. Both save, back the notebook up under `backupRoot`, and
    // then call the stock function the confirmation dialog would call.
    bool clearPage(
        FirmwareApi& api,
        QWidget* notebook,
        char const* backupRoot,
        QString* backupPath,
        QString* errorDetail) const;
    bool deletePage(
        FirmwareApi& api,
        QWidget* notebook,
        char const* backupRoot,
        QString* backupPath,
        QString* errorDetail) const;

private:
    typedef void (*PageInkFn)(void* result, void* page);
    typedef void (*InkStrokeAtFn)(void* result, void const* ink, int index);
    typedef void (*StrokeSampleCountFn)(void* result, void const* stroke);
    typedef void (*StrokePointsFn)(
        void* result, void const* stroke, int first, int count, void* out);
    typedef void (*EngineErrorDtorFn)(void* error);
    // r0 = result String, r1 = editor, r2 = &selection, r3 = MimeType,
    // [sp] = &overrides (EditorImpl::export_, ELF 0x43c744).
    typedef void (*EditorExportFn)(
        IInkStringStorage* result,
        void* editor,
        std::shared_ptr<void> selection,
        int mimeType,
        SharedParameterSet overrides);
    typedef SharedParameterSet (*EngineCreateParameterSetFn)(void* engine);
    typedef void (*ParameterSetSetBooleanFn)(
        void* paramSet, IInkStringStorage const& key, bool value);
    typedef void (*NotePadFn)(void* notePad);
    typedef void (*WidgetFn)(void* widget);

    PageInkFn pageInk_;
    InkStrokeAtFn inkStrokeAt_;
    StrokeSampleCountFn strokeSampleCount_;
    StrokePointsFn strokePoints_;
    EngineErrorDtorFn engineErrorDtor_;
    EditorExportFn editorExport_;
    EngineCreateParameterSetFn engineCreateParameterSet_;
    ParameterSetSetString parameterSetSetString_;
    ParameterSetSetBooleanFn parameterSetSetBoolean_;
    NotePadFn notePadQuit_;
    NotePadFn notePadHideMenu_;
    NotePadFn notePadShowMenu_;
    NotePadFn notePadRefresh_;
    WidgetFn widgetClear_;
    WidgetFn widgetDeletePage_;
};

} // namespace agent_content
} // namespace cnt
