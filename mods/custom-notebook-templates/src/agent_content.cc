#include "agent_content.h"

#include "firmware_api.h"
#include "firmware_resolver.h"
#include "notebook_widget.h"
#include "page_io.h"
#include "settings.h"

#include <QByteArray>
#include <QJsonArray>
#include <QPointer>
#include <QTimer>
#include <QWidget>

#include <cstring>
#include <string>
#include <vector>

namespace cnt {
namespace agent_content {
namespace {

// libiink.so, byte-identical on firmware 4.38.23697 and 4.38.23852. Calling
// conventions were read from each callee and one compiled caller
// (notes/AGENT_INK.md, "Direct engine requests").
char const kPageInkSymbol[] = "_ZN3atk4core4Page3inkEv";
uintptr_t const kPageInkVma = 0x9fa888;
char const kInkStrokeAtSymbol[] = "_ZNK8myscript3ink3Ink12getStrokeAt_Ei";
uintptr_t const kInkStrokeAtVma = 0xba7fa4;
char const kStrokeSampleCountSymbol[] =
    "_ZNK8myscript3ink9InkStroke15getSampleCount_Ev";
uintptr_t const kStrokeSampleCountVma = 0xba24f8;
char const kStrokePointsSymbol[] =
    "_ZNK8myscript3ink9InkStroke10getPoints_EiiPNS0_5PointE";
uintptr_t const kStrokePointsVma = 0xba2be4;
char const kEngineErrorDtorSymbol[] = "_ZN8myscript6engine11EngineErrorD1Ev";
uintptr_t const kEngineErrorDtorVma = 0x3e4f0c;
char const kEditorExportSymbol[] =
    "_ZN8myscript4iink10EditorImpl7export_ESt10shared_ptrINS0_16ContentSelectionEENS0_8MimeTypeES2_INS0_12ParameterSetEE";
uintptr_t const kEditorExportVma = 0x43c744;
char const kEngineCreateParameterSetSymbol[] =
    "_ZN8myscript4iink10EngineImpl18createParameterSetEv";
uintptr_t const kEngineCreateParameterSetVma = 0x4463c4;
// EngineImpl's vtable slot for createParameterSet. The engine pointer is
// only used as `this` when this slot holds the pinned function itself.
uintptr_t const kEngineCreateParameterSetSlot = 0x24;
char const kParameterSetSetStringSymbol[] =
    "_ZN8myscript4iink16ParameterSetImpl9setStringERKNS0_6StringES4_";
uintptr_t const kParameterSetSetStringVma = 0x492e20;
char const kParameterSetSetBooleanSymbol[] =
    "_ZN8myscript4iink16ParameterSetImpl10setBooleanERKNS0_6StringEb";
uintptr_t const kParameterSetSetBooleanVma = 0x493a90;

// libiinknote.so (identical code on both firmwares).
char const kNotePadQuitSymbol[] = "_ZN11IInkNotePad4quitEv";
uintptr_t const kNotePadQuitVma = 0x4af60;
char const kNotePadHideMenuSymbol[] = "_ZN11IInkNotePad12hideNoteMenuEv";
uintptr_t const kNotePadHideMenuVma = 0x4ae9c;
char const kNotePadShowMenuSymbol[] = "_ZN11IInkNotePad12showNoteMenuEv";
uintptr_t const kNotePadShowMenuVma = 0x4ae7c;
char const kNotePadRefreshSymbol[] = "_ZN11IInkNotePad7refreshEv";
uintptr_t const kNotePadRefreshVma = 0x4af7c;
char const kWidgetClearSymbol[] = "_ZN17IInkNotePadWidget5clearEv";
uintptr_t const kWidgetClearVma = 0x63c70;
char const kWidgetDeletePageSymbol[] = "_ZN17IInkNotePadWidget10deletePageEv";
uintptr_t const kWidgetDeletePageVma = 0x63dd4;

enum Limits {
    kMimeText = 0x1,
    kMimeHtml = 0x2,
    kMimeSvg = 0x40,
    kMimeJiix = 0x80,
    kMaximumStrokes = 20000,
    kMaximumSamplesPerStroke = 20000,
    kMaximumReturnedPoints = 200000,
    kMaximumExportBytes = 1024 * 1024
};

char const kExportTemporaryFile[] = "/tmp/knp-agent/files/export.tmp";

struct PageBox {
    alignas(8) unsigned char bytes[64];
    FirmwareApi& api;
    bool constructed;
    explicit PageBox(FirmwareApi& api_) : api(api_), constructed(false) {
        std::memset(bytes, 0, sizeof(bytes));
    }
    ~PageBox() {
        if (constructed)
            api.pageDestructor(bytes);
    }
};

// A myscript ManagedObject handle: one engine reference.
struct HandleBox {
    void* reference[4];
    FirmwareApi& api;
    bool constructed;
    explicit HandleBox(FirmwareApi& api_) : api(api_), constructed(false) {
        std::memset(reference, 0, sizeof(reference));
    }
    ~HandleBox() {
        if (constructed && reference[0])
            api.managedObjectDestructor(reference);
    }
};

// Expected<InkStroke>: {bool ok @0; InkStroke handle @4; EngineError @8}.
struct ExpectedStroke {
    unsigned char ok;
    void* handle;
    void* error[6];
};
// Expected<int>: {bool ok @0; int value @4; EngineError @8}.
struct ExpectedInt {
    unsigned char ok;
    int value;
    void* error[6];
};
// Expected<void>: {bool ok @0; EngineError @4}.
struct ExpectedVoid {
    unsigned char ok;
    void* error[6];
};
struct InkPoint {
    float x;
    float y;
};
static_assert(sizeof(InkPoint) == 8, "unexpected ink Point ABI");

struct ScopedString {
    IInkStringStorage value;
    ScopedString(FirmwareApi& api, char const* utf8) {
        value.impl = nullptr;
        if (api.iinkStringCtor && utf8)
            api.iinkStringCtor(&value, utf8);
    }
    ~ScopedString() {
        delete value.impl;
    }
};

QWidget* notePadOf(QWidget* notebook) {
    for (QWidget* w = notebook ? notebook->parentWidget() : nullptr;
            w; w = w->parentWidget()) {
        if (w->inherits("IInkNotePad"))
            return w;
    }
    return nullptr;
}

} // namespace

Engine::Engine()
    : pageInk_(nullptr),
      inkStrokeAt_(nullptr),
      strokeSampleCount_(nullptr),
      strokePoints_(nullptr),
      engineErrorDtor_(nullptr),
      editorExport_(nullptr),
      engineCreateParameterSet_(nullptr),
      parameterSetSetString_(nullptr),
      parameterSetSetBoolean_(nullptr),
      notePadQuit_(nullptr),
      notePadHideMenu_(nullptr),
      notePadShowMenu_(nullptr),
      notePadRefresh_(nullptr),
      widgetClear_(nullptr),
      widgetDeletePage_(nullptr) {}

void Engine::resolve(
        FirmwareApi const& api, void* iinkHandle, void* iinknoteHandle) {
    if (iinkHandle) {
        if (!api.editorGetPart || !api.partGetPage || !api.pageDestructor
                || !api.managedObjectDestructor || !api.editorGetRenderer
                || !api.rendererGetViewTransform
                || !resolvePinned(iinkHandle, kPageInkSymbol,
                    kPageInkVma, &pageInk_)
                || !resolvePinned(iinkHandle, kInkStrokeAtSymbol,
                    kInkStrokeAtVma, &inkStrokeAt_)
                || !resolvePinned(iinkHandle, kStrokeSampleCountSymbol,
                    kStrokeSampleCountVma, &strokeSampleCount_)
                || !resolvePinned(iinkHandle, kStrokePointsSymbol,
                    kStrokePointsVma, &strokePoints_)
                || !resolvePinned(iinkHandle, kEngineErrorDtorSymbol,
                    kEngineErrorDtorVma, &engineErrorDtor_)) {
            pageInk_ = nullptr;
            inkStrokeAt_ = nullptr;
            strokeSampleCount_ = nullptr;
            strokePoints_ = nullptr;
            trace("agent-content: stroke reading unavailable");
        }
        if (!api.editorGetEngine || !api.iinkStringCtor
                || !api.iinkStringToStdString
                || !resolvePinned(iinkHandle, kEditorExportSymbol,
                    kEditorExportVma, &editorExport_)
                || !resolvePinned(iinkHandle, kEngineCreateParameterSetSymbol,
                    kEngineCreateParameterSetVma, &engineCreateParameterSet_)
                || !resolvePinned(iinkHandle, kParameterSetSetStringSymbol,
                    kParameterSetSetStringVma, &parameterSetSetString_)
                || !resolvePinned(iinkHandle, kParameterSetSetBooleanSymbol,
                    kParameterSetSetBooleanVma, &parameterSetSetBoolean_)) {
            editorExport_ = nullptr;
            engineCreateParameterSet_ = nullptr;
            trace("agent-content: text export unavailable");
        }
    }
    if (iinknoteHandle) {
        if (!resolvePinned(iinknoteHandle, kNotePadHideMenuSymbol,
                    kNotePadHideMenuVma, &notePadHideMenu_)
                || !resolvePinned(iinknoteHandle, kNotePadShowMenuSymbol,
                    kNotePadShowMenuVma, &notePadShowMenu_)) {
            notePadHideMenu_ = nullptr;
            notePadShowMenu_ = nullptr;
        }
        if (!resolvePinned(iinknoteHandle, kNotePadQuitSymbol,
                kNotePadQuitVma, &notePadQuit_)) {
            notePadQuit_ = nullptr;
        }
        if (!resolvePinned(iinknoteHandle, kNotePadRefreshSymbol,
                    kNotePadRefreshVma, &notePadRefresh_)
                || !resolvePinned(iinknoteHandle, kWidgetClearSymbol,
                    kWidgetClearVma, &widgetClear_)) {
            widgetClear_ = nullptr;
        }
        if (!resolvePinned(iinknoteHandle, kWidgetDeletePageSymbol,
                kWidgetDeletePageVma, &widgetDeletePage_)) {
            widgetDeletePage_ = nullptr;
        }
    }
}

Capabilities Engine::capabilities() const {
    Capabilities cap;
    cap.readStrokes = pageInk_ && inkStrokeAt_ && strokeSampleCount_
        && strokePoints_ && engineErrorDtor_;
    cap.exportText = editorExport_ && engineCreateParameterSet_;
    cap.noteMenu = notePadHideMenu_ && notePadShowMenu_;
    cap.close = notePadQuit_ != nullptr;
    cap.clearPage = widgetClear_ != nullptr;
    cap.deletePage = widgetDeletePage_ != nullptr;
    return cap;
}

bool Engine::readStrokes(
        FirmwareApi& api,
        QWidget* notebook,
        QPoint const& pageOrigin,
        int strokeCount,
        QJsonObject const& request,
        QJsonObject* response,
        QString* errorCode,
        QString* errorDetail) const {
    if (!capabilities().readStrokes) {
        *errorCode = QLatin1String("unavailable");
        *errorDetail = QLatin1String("read-strokes");
        return false;
    }
    int detail = request.value(QLatin1String("detail")).toInt(8);
    if (detail < 0)
        detail = 0;
    if (detail > 256)
        detail = 256;
    bool hasBox = false;
    double bx = 0, by = 0, bw = 0, bh = 0;
    if (request.contains(QLatin1String("box"))) {
        QJsonArray const box = request.value(QLatin1String("box")).toArray();
        if (box.size() != 4) {
            *errorCode = QLatin1String("bad-box");
            return false;
        }
        bx = box.at(0).toDouble();
        by = box.at(1).toDouble();
        bw = box.at(2).toDouble();
        bh = box.at(3).toDouble();
        hasBox = true;
    }
    void* const editor = notebook_widget::notePadEditor(notebook);
    if (!editor) {
        *errorCode = QLatin1String("not-usable");
        return false;
    }
    if (strokeCount < 0) {
        *errorCode = QLatin1String("read-failed");
        *errorDetail = QLatin1String("stroke count unavailable");
        return false;
    }
    try {
        SharedPart const part = api.editorGetPart(editor);
        SharedRenderer const renderer = api.editorGetRenderer(editor);
        if (!part || !renderer) {
            *errorCode = QLatin1String("not-usable");
            *errorDetail = QLatin1String("no-part-or-renderer");
            return false;
        }
        RendererViewTransformOpaque const view =
            api.rendererGetViewTransform(renderer.get());
        PageBox page(api);
        api.partGetPage(page.bytes, part.get());
        page.constructed = true;
        HandleBox ink(api);
        pageInk_(ink.reference, page.bytes);
        ink.constructed = true;
        if (!ink.reference[0]) {
            *errorCode = QLatin1String("read-failed");
            *errorDetail = QLatin1String("no-ink");
            return false;
        }
        QJsonArray strokes;
        std::vector<InkPoint> points;
        int returnedPoints = 0;
        int total = 0;
        int unreadable = 0;
        bool truncated = false;
        // The count comes from the engine, so no index past the end is asked.
        int const limit = strokeCount < kMaximumStrokes
            ? strokeCount : static_cast<int>(kMaximumStrokes);
        for (int index = 0; index < limit; ++index) {
            ExpectedStroke got;
            std::memset(&got, 0, sizeof(got));
            inkStrokeAt_(&got, ink.reference, index);
            bool const gotOk = got.ok != 0 && got.handle != nullptr;
            HandleBox stroke(api);
            stroke.reference[0] = got.handle;
            stroke.constructed = gotOk;
            engineErrorDtor_(got.error);
            if (!gotOk) {
                *errorCode = QLatin1String("read-failed");
                *errorDetail = QLatin1String("stroke ")
                    + QString::number(index) + QLatin1String(" of ")
                    + QString::number(strokeCount);
                return false;
            }
            ++total;

            ExpectedInt count;
            std::memset(&count, 0, sizeof(count));
            strokeSampleCount_(&count, stroke.reference);
            bool const countOk = count.ok != 0;
            int const samples = count.value;
            engineErrorDtor_(count.error);
            if (!countOk || samples < 1
                    || samples > kMaximumSamplesPerStroke) {
                ++unreadable;
                continue;
            }

            points.resize(static_cast<size_t>(samples));
            ExpectedVoid read;
            std::memset(&read, 0, sizeof(read));
            strokePoints_(&read, stroke.reference, 0, samples, points.data());
            bool const readOk = read.ok != 0;
            engineErrorDtor_(read.error);
            if (!readOk) {
                ++unreadable;
                continue;
            }

            double minX = 0, minY = 0, maxX = 0, maxY = 0;
            std::vector<double> screen(static_cast<size_t>(samples) * 2);
            for (int i = 0; i < samples; ++i) {
                double const mx = points[static_cast<size_t>(i)].x;
                double const my = points[static_cast<size_t>(i)].y;
                double const sx =
                    view.xx * mx + view.xy * my + view.x0 + pageOrigin.x();
                double const sy =
                    view.yx * mx + view.yy * my + view.y0 + pageOrigin.y();
                screen[static_cast<size_t>(i) * 2] = sx;
                screen[static_cast<size_t>(i) * 2 + 1] = sy;
                if (i == 0 || sx < minX) minX = sx;
                if (i == 0 || sx > maxX) maxX = sx;
                if (i == 0 || sy < minY) minY = sy;
                if (i == 0 || sy > maxY) maxY = sy;
            }
            if (hasBox && (maxX < bx || minX > bx + bw
                    || maxY < by || minY > by + bh)) {
                continue;
            }
            QJsonObject entry;
            entry.insert(QLatin1String("index"), index);
            entry.insert(QLatin1String("samples"), samples);
            QJsonArray box;
            box.append(static_cast<int>(minX + 0.5));
            box.append(static_cast<int>(minY + 0.5));
            box.append(static_cast<int>(maxX - minX + 0.5));
            box.append(static_cast<int>(maxY - minY + 0.5));
            entry.insert(QLatin1String("box"), box);
            if (detail > 0 && !truncated) {
                int const take = samples < detail ? samples : detail;
                if (returnedPoints + take > kMaximumReturnedPoints) {
                    truncated = true;
                } else {
                    QJsonArray polyline;
                    for (int k = 0; k < take; ++k) {
                        int const i = take == 1
                            ? 0 : (k * (samples - 1)) / (take - 1);
                        polyline.append(static_cast<int>(
                            screen[static_cast<size_t>(i) * 2] + 0.5));
                        polyline.append(static_cast<int>(
                            screen[static_cast<size_t>(i) * 2 + 1] + 0.5));
                    }
                    entry.insert(QLatin1String("points"), polyline);
                    returnedPoints += take;
                }
            }
            strokes.append(entry);
        }
        response->insert(QLatin1String("stroke_total"), total);
        response->insert(QLatin1String("ink_strokes"), strokeCount);
        if (unreadable > 0)
            response->insert(QLatin1String("strokes_unreadable"), unreadable);
        if (strokeCount > limit)
            response->insert(QLatin1String("strokes_truncated"), true);
        response->insert(QLatin1String("strokes"), strokes);
        response->insert(QLatin1String("points_format"),
            QLatin1String("x0,y0,x1,y1,... screen pixels"));
        if (truncated)
            response->insert(QLatin1String("points_truncated"), true);
        return true;
    } catch (...) {
        *errorCode = QLatin1String("read-failed");
        *errorDetail = QLatin1String("engine threw");
        return false;
    }
}

bool Engine::strokeAnchors(
        FirmwareApi& api,
        QWidget* notebook,
        int strokeCount,
        std::vector<float>* anchors) const {
    anchors->clear();
    void* const editor = notebook_widget::notePadEditor(notebook);
    if (!capabilities().readStrokes || !editor || strokeCount < 0
            || strokeCount > kMaximumStrokes) {
        return false;
    }
    try {
        SharedPart const part = api.editorGetPart(editor);
        if (!part)
            return false;
        PageBox page(api);
        api.partGetPage(page.bytes, part.get());
        page.constructed = true;
        HandleBox ink(api);
        pageInk_(ink.reference, page.bytes);
        ink.constructed = true;
        if (!ink.reference[0])
            return false;
        anchors->resize(static_cast<size_t>(strokeCount) * 4);
        for (int index = 0; index < strokeCount; ++index) {
            ExpectedStroke got;
            std::memset(&got, 0, sizeof(got));
            inkStrokeAt_(&got, ink.reference, index);
            bool const gotOk = got.ok != 0 && got.handle != nullptr;
            HandleBox stroke(api);
            stroke.reference[0] = got.handle;
            stroke.constructed = gotOk;
            engineErrorDtor_(got.error);
            if (!gotOk) {
                anchors->clear();
                return false;
            }
            ExpectedInt count;
            std::memset(&count, 0, sizeof(count));
            strokeSampleCount_(&count, stroke.reference);
            bool const countOk = count.ok != 0;
            int const samples = count.value;
            engineErrorDtor_(count.error);
            if (!countOk || samples < 1)
                return false;
            InkPoint ends[2];
            for (int k = 0; k < 2; ++k) {
                ExpectedVoid read;
                std::memset(&read, 0, sizeof(read));
                strokePoints_(&read, stroke.reference,
                    k == 0 ? 0 : samples - 1, 1, &ends[k]);
                bool const readOk = read.ok != 0;
                engineErrorDtor_(read.error);
                if (!readOk)
                    return false;
            }
            size_t const at = static_cast<size_t>(index) * 4;
            (*anchors)[at] = ends[0].x;
            (*anchors)[at + 1] = ends[0].y;
            (*anchors)[at + 2] = ends[1].x;
            (*anchors)[at + 3] = ends[1].y;
        }
        return true;
    } catch (...) {
        anchors->clear();
        return false;
    }
}

bool Engine::exportText(
        FirmwareApi& api,
        QWidget* notebook,
        QJsonObject const& request,
        QJsonObject* response,
        QString* errorCode,
        QString* errorDetail) const {
    if (!capabilities().exportText) {
        *errorCode = QLatin1String("unavailable");
        *errorDetail = QLatin1String("read-text");
        return false;
    }
    QString const what = request.value(QLatin1String("what")).toString();
    // The engine refuses (throws) a type the page's content does not offer.
    int const mime = what == QLatin1String("jiix") ? kMimeJiix
        : what == QLatin1String("html") ? kMimeHtml
        : what == QLatin1String("svg") ? kMimeSvg : kMimeText;
    void* const editor = notebook_widget::notePadEditor(notebook);
    if (!editor) {
        *errorCode = QLatin1String("not-usable");
        return false;
    }
    try {
        SharedEngine const engine = api.editorGetEngine(editor);
        if (!engine) {
            *errorCode = QLatin1String("read-failed");
            *errorDetail = QLatin1String("no-engine");
            return false;
        }
        // Use the engine pointer as EngineImpl's `this` only when its vtable
        // slot is the pinned function itself (no adjusting thunk).
        void** const vtable = *reinterpret_cast<void***>(engine.get());
        if (!vtable || !pointerMatchesVma(
                vtable[kEngineCreateParameterSetSlot / sizeof(void*)],
                kEngineCreateParameterSetVma)) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("engine layout");
            return false;
        }
        SharedParameterSet const overrides =
            engineCreateParameterSet_(engine.get());
        if (!overrides) {
            *errorCode = QLatin1String("read-failed");
            *errorDetail = QLatin1String("no-parameter-set");
            return false;
        }
        // The export goes through a temporary file; keep it on tmpfs.
        ScopedString tempKey(api, "export.temporary-file");
        ScopedString tempValue(api, kExportTemporaryFile);
        ScopedString strokesKey(api, "export.jiix.strokes");
        if (!tempKey.value.impl || !tempValue.value.impl
                || !strokesKey.value.impl) {
            *errorCode = QLatin1String("read-failed");
            return false;
        }
        parameterSetSetString_(
            overrides.get(), tempKey.value, tempValue.value);
        if (mime == kMimeJiix) {
            parameterSetSetBoolean_(
                overrides.get(), strokesKey.value,
                request.value(QLatin1String("strokes")).toBool(false));
        }
        IInkStringStorage out = {nullptr};
        editorExport_(&out, editor, std::shared_ptr<void>(), mime, overrides);
        if (!out.impl) {
            response->insert(QLatin1String("content"), QString());
            return true;
        }
        std::string utf8;
        api.iinkStringToStdString(&utf8, &out);
        delete out.impl;
        if (utf8.size() > static_cast<size_t>(kMaximumExportBytes)) {
            *errorCode = QLatin1String("too-large");
            *errorDetail = QString::number(
                static_cast<int>(utf8.size() / 1024)) + QLatin1String(" KiB");
            return false;
        }
        response->insert(QLatin1String("what"), what);
        response->insert(QLatin1String("content"),
            QString::fromUtf8(utf8.data(), static_cast<int>(utf8.size())));
        return true;
    } catch (std::exception const& error) {
        *errorCode = QLatin1String("read-failed");
        *errorDetail = QString::fromLatin1(error.what()).left(200);
        return false;
    } catch (...) {
        *errorCode = QLatin1String("read-failed");
        *errorDetail = QLatin1String("engine threw");
        return false;
    }
}

bool Engine::setNoteMenu(
        QWidget* notebook, bool visible, QString* errorDetail) const {
    QWidget* const notePad = notePadOf(notebook);
    if (!capabilities().noteMenu || !notePad) {
        *errorDetail = QLatin1String("note-menu");
        return false;
    }
    try {
        (visible ? notePadShowMenu_ : notePadHideMenu_)(notePad);
        return true;
    } catch (...) {
        *errorDetail = QLatin1String("note-menu threw");
        return false;
    }
}

bool Engine::close(
        FirmwareApi& api,
        QWidget* notebook,
        QObject* owner,
        QString* errorDetail) const {
    QWidget* const notePad = notePadOf(notebook);
    if (!notePadQuit_ || !notePad || !owner || !api.widgetSave) {
        *errorDetail = QLatin1String("close");
        return false;
    }
    try {
        api.widgetSave(notebook);
    } catch (...) {
        *errorDetail = QLatin1String("save threw");
        return false;
    }
    // IInkNotePad::quit pops whatever view is on top, so it runs from the
    // event loop and only while the notebook is still the visible view.
    QTimer* const timer = new QTimer(owner);
    timer->setSingleShot(true);
    QPointer<QWidget> const guard(notePad);
    NotePadFn const quit = notePadQuit_;
    QObject::connect(timer, &QTimer::timeout, [timer, guard, quit]() {
        timer->deleteLater();
        if (!guard || !guard->isVisible())
            return;
        try {
            quit(guard.data());
        } catch (...) {
        }
    });
    timer->start(150);
    return true;
}

namespace {

bool backupBefore(
        FirmwareApi& api,
        QWidget* notebook,
        char const* backupRoot,
        char const* label,
        QString* backupPath,
        QString* errorDetail) {
    if (!api.widgetSave || !api.widgetFilePath || !backupRoot) {
        *errorDetail = QLatin1String("backup unavailable");
        return false;
    }
    api.widgetSave(notebook);
    QString const path = api.widgetFilePath(notebook);
    if (path.isEmpty()) {
        *errorDetail = QLatin1String("no notebook path");
        return false;
    }
    return page_io::backupNotebookPath(
        path, QLatin1String(backupRoot), QLatin1String(label),
        backupPath, errorDetail);
}

} // namespace

bool Engine::clearPage(
        FirmwareApi& api,
        QWidget* notebook,
        char const* backupRoot,
        QString* backupPath,
        QString* errorDetail) const {
    if (!widgetClear_) {
        *errorDetail = QLatin1String("clear");
        return false;
    }
    try {
        if (!backupBefore(api, notebook, backupRoot, "Clear page",
                backupPath, errorDetail)) {
            return false;
        }
        widgetClear_(notebook);
        QWidget* const notePad = notePadOf(notebook);
        if (notePad && notePadRefresh_)
            notePadRefresh_(notePad);
        // Not saved here: the engine may still be working on the clear. The
        // client waits for it to go idle and then sends "save".
        return true;
    } catch (...) {
        *errorDetail = QLatin1String("clear threw");
        return false;
    }
}

bool Engine::deletePage(
        FirmwareApi& api,
        QWidget* notebook,
        char const* backupRoot,
        QString* backupPath,
        QString* errorDetail) const {
    if (!widgetDeletePage_) {
        *errorDetail = QLatin1String("delete");
        return false;
    }
    try {
        if (!backupBefore(api, notebook, backupRoot, "Delete page",
                backupPath, errorDetail)) {
            return false;
        }
        widgetDeletePage_(notebook);
        return true;
    } catch (...) {
        *errorDetail = QLatin1String("delete threw");
        return false;
    }
}

} // namespace agent_content
} // namespace cnt
