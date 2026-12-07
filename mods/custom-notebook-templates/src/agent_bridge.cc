#include "agent_bridge.h"

#include "agent_content.h"
#include "agent_selection.h"
#include "plugin_runtime.h"
#include "firmware_api.h"
#include "firmware_resolver.h"
#include "notebook_gestures.h"
#include "notebook_widget.h"
#include "settings.h"
#include "templates.h"

#include <QFileInfo>
#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QFile>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QPoint>
#include <QPointF>
#include <QRect>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QTouchDevice>
#include <QTouchEvent>
#include <QVector>

#include <vector>
#include <QWidget>
#include <QWindow>

#include <cstring>
#include <dlfcn.h>
#include <sys/stat.h>
#include <sys/types.h>

namespace cnt {
namespace agent_bridge {
namespace {

int const kProtocolVersion = 5;
int const kSaveSettleMs = 20000;

char const kRoot[] = "/tmp/knp-agent";
char const kInbox[] = "/tmp/knp-agent/in";
char const kOutbox[] = "/tmp/knp-agent/out";
// Uploaded images wait here (tmpfs) until a `background` request converts
// them; the bridge reads images from nowhere else.
char const kFiles[] = "/tmp/knp-agent/files";

qint64 const kMaximumRequestBytes = 8 * 1024 * 1024;
int const kMaximumStrokes = 20000;
int const kMaximumPoints = 400000;

// IInkTool values (IInkNotePadWidget::setActiveTool's jump table, ELF
// 0x62194): 1/2 erasers, 3 highlighter, 4..7 pens, 8 lasso.
enum Tool {
    ObjectEraserTool = 1,
    BrushEraserTool = 2,
    HighlighterTool = 3,
    FirstPenTool = 4,
    LastPenTool = 7,
    LassoTool = 8,
};

// IInkNotePadWidget fields, read only. libiinknote.so is identical on both
// supported firmwares, and start() refuses to run unless the pinned
// activeTool/setToolTheme symbols prove that exact library is loaded.
enum NotePadOffset {
    LastStylusToolOffset = 0xa0,   // stylusTouchBegin, ELF 0x622e0
    UserSelectedToolOffset = 0xb0, // setUserSelectedTool, ELF 0x584c4
    SavedEraserToolOffset = 0xb8,  // setEraserTool, ELF 0x608e0
    PenThemeOffset = 0xc0,         // activeToolTheme, ELF 0x584e4
    HighlighterThemeOffset = 0xe8,
};

// IInkToolTheme (setToolTheme copies exactly these fields, ELF 0x62200).
struct ToolTheme {
    int tool;
    int padding;
    double brushSize;
    unsigned char color[16];
    int sizeIndex;
    int colorIndex;
};

typedef void (*ThemeSetInt)(void* theme, int value);
typedef void* (*StylusManagerInstance)();
typedef int (*StylusManagerTool)(void const* manager);

char const kThemeSetToolSymbol[] = "_ZN13IInkToolTheme7setToolE8IInkTool";
uintptr_t const kThemeSetToolVma = 0x76eb0;
char const kThemeSetSizeIndexSymbol[] =
    "_ZN13IInkToolTheme17setBrushSizeIndexEi";
uintptr_t const kThemeSetSizeIndexVma = 0x76c78;
char const kThemeSetColorIndexSymbol[] =
    "_ZN13IInkToolTheme18setBrushColorIndexEi";
uintptr_t const kThemeSetColorIndexVma = 0x76db4;

char const kStylusManagerInstanceSymbol[] =
    "_ZN13StylusManager14sharedInstanceEv";
char const kStylusManagerToolSymbol[] = "_ZNK13StylusManager4toolEv";
// StylusManager::tool() is `push {r7}; add r7,sp,#0; ldr r0,[r0,#8]; mov
// sp,r7; pop {r7}; bx lr` in firmware 4.38.23852's libnickel (the only one
// checked). The bridge only calls it when the loaded function is
// byte-identical; on anything else strokes stay disabled.
unsigned char const kStylusManagerToolCode[] = {
    0x80, 0xb4, 0x00, 0xaf, 0x80, 0x68, 0xbd, 0x46,
    0x5d, 0xf8, 0x04, 0x7b, 0x70, 0x47,
};

// Read-only MyScript queries (libiink.so, byte-identical on 4.38.23697 and
// 4.38.23852). Each is called only when its symbol sits at the pinned
// address; otherwise the matching status field is simply absent.
//
// atk::core::Page::ink() returns a myscript::ink::Ink by value: one engine
// reference, released by ManagedObject's destructor (as Page::ink itself
// does for its temporaries, ELF 0x9faa4e).
typedef void (*PageInk)(void* result, void* page);
char const kPageInkSymbol[] = "_ZN3atk4core4Page3inkEv";
uintptr_t const kPageInkVma = 0x9fa888;
// Ink::getStrokeCount_() fills {bool ok; int value; EngineError error} and
// never throws (ELF 0xba7d58). The EngineError at +8 holds a std::string.
typedef void (*InkStrokeCount)(void* result, void const* ink);
char const kInkStrokeCountSymbol[] =
    "_ZNK8myscript3ink3Ink15getStrokeCount_Ev";
uintptr_t const kInkStrokeCountVma = 0xba7d58;
typedef void (*EngineErrorDestructor)(void* error);
char const kEngineErrorDestructorSymbol[] =
    "_ZN8myscript6engine11EngineErrorD1Ev";
uintptr_t const kEngineErrorDestructorVma = 0x3e4f0c;
// EditorImpl::isIdle(): true when the engine has no pending work.
typedef bool (*EditorIsIdle)(void* editor);
char const kEditorIsIdleSymbol[] = "_ZN8myscript4iink10EditorImpl6isIdleEv";
uintptr_t const kEditorIsIdleVma = 0x425e28;

// Page turns (libiinknote.so). swipePage(back, n) is what a swipe and the
// page keys call: it leaves handwriting mode, then scrollTo(value -/+ n)
// unless already at that end (ELF 0x65bcc).
typedef void (*SwipePage)(QWidget* notebook, bool back, int pages);
char const kSwipePageSymbol[] = "_ZN17IInkNotePadWidget9swipePageEbi";
uintptr_t const kSwipePageVma = 0x65bcc;
typedef int (*ScrollQuery)(QWidget const* notebook);
char const kScrollValueSymbol[] = "_ZNK17IInkNotePadWidget11scrollValueEv";
uintptr_t const kScrollValueVma = 0x59d18;
char const kScrollMaximumSymbol[] =
    "_ZNK17IInkNotePadWidget13scrollMaximumEv";
uintptr_t const kScrollMaximumVma = 0x59e9c;

template <typename Value>
Value readField(QWidget const* widget, int offset) {
    Value value;
    std::memcpy(
        &value, reinterpret_cast<char const*>(widget) + offset, sizeof(value));
    return value;
}

bool validRequestId(QString const& id) {
    if (id.isEmpty() || id.size() > 64)
        return false;
    for (int i = 0; i < id.size(); ++i) {
        ushort const c = id.at(i).unicode();
        bool const ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok)
            return false;
    }
    return true;
}

QObject* findToolBar(QWidget* notebook) {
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

// The MyScript reference EditorWidget that owns the page surface. Its stylus
// handlers map each touch point from global coordinates into this widget.
QWidget* findEditorWidget(QWidget* notebook) {
    QWidget* found = nullptr;
    QList<QWidget*> const widgets = notebook->findChildren<QWidget*>();
    for (int i = 0; i < widgets.size(); ++i) {
        QWidget* const widget = widgets.at(i);
        if (!widget || !widget->metaObject())
            continue;
        char const* const name = widget->metaObject()->className();
        if (!name || !std::strstr(name, "EditorWidget"))
            continue;
        if (found)
            return nullptr;
        found = widget;
    }
    return found;
}

QJsonObject themeJson(ToolTheme const& theme) {
    QJsonObject object;
    object.insert(QLatin1String("tool"), theme.tool);
    object.insert(QLatin1String("size_index"), theme.sizeIndex);
    object.insert(QLatin1String("color_index"), theme.colorIndex);
    object.insert(QLatin1String("brush_size"), theme.brushSize);
    return object;
}

struct Stroke {
    QVector<QPoint> points;
};

struct Job {
    bool active;
    QString id;
    QString op;
    QVector<Stroke> strokes;
    int stroke;
    int point;
    bool down;
    QPoint last;
    quint32 timestamp;
    int expectedTool;
    int pointIntervalMs;
    int strokeGapMs;
    int batch;
    double pressure;
    int sentStrokes;
    int sentPoints;
    bool cancelRequested;
    QString cancelReason;
    // Real-time pacing and measurement.
    int wallGapMs;       // real time between a pen-up and the next pen-down
    bool waitIdle;       // hold the next pen-down until the engine is idle
    int idleTimeoutMs;   // ...but never longer than this
    bool countStrokes;   // record the page's stroke count after each stroke
    bool settling;       // all strokes sent; waiting for the engine
    qint64 penUpAt;      // job clock at the last pen-up
    qint64 idleWaitMs;   // total time spent waiting for the engine
    int idleTimeouts;
    int busyAtPenDown;   // pen-downs sent while the engine was still busy
    int inkBefore;
    QVector<int> counts; // counts[i]: page stroke count after stroke i
    QElapsedTimer elapsed;

    Job()
        : active(false), stroke(0), point(0), down(false), timestamp(0),
          expectedTool(0), pointIntervalMs(4), strokeGapMs(80), batch(16),
          pressure(0.5), sentStrokes(0), sentPoints(0),
          cancelRequested(false), wallGapMs(0), waitIdle(false),
          idleTimeoutMs(1500), countStrokes(false), settling(false),
          penUpAt(0), idleWaitMs(0), idleTimeouts(0), busyAtPenDown(0),
          inkBefore(-1) {}
};

class Bridge final : public QObject {
public:
    Bridge(
            FirmwareApi& api,
            notebook_gestures::RuntimeState& notebooks,
            Services const& services,
            QObject* parent)
        : QObject(parent),
          api_(api),
          notebooks_(notebooks),
          services_(services),
          pageInk_(nullptr),
          inkStrokeCount_(nullptr),
          engineErrorDestructor_(nullptr),
          editorIsIdle_(nullptr),
          swipePage_(nullptr),
          scrollValue_(nullptr),
          scrollMaximum_(nullptr),
          watcher_(nullptr),
          timer_(nullptr),
          themeSetTool_(nullptr),
          themeSetSizeIndex_(nullptr),
          themeSetColorIndex_(nullptr),
          stylusManager_(nullptr),
          stylusManagerTool_(nullptr),
          sending_(false),
          filterInstalled_(false),
          clock_(1000) {}

    bool initialize(void* iinknoteHandle) {
        // tmpfs only: nothing here touches the FAT user partition.
        ::mkdir(kRoot, 0700);
        ::mkdir(kInbox, 0700);
        ::mkdir(kOutbox, 0700);
        ::mkdir(kFiles, 0700);
        QDir inbox((QLatin1String(kInbox)));
        QDir outbox((QLatin1String(kOutbox)));
        if (!inbox.exists() || !outbox.exists())
            return false;
        removeAll(inbox);
        removeAll(outbox);
        removeAll(QDir(QLatin1String(kFiles)));

        if (!resolvePinned(iinknoteHandle, kThemeSetToolSymbol,
                    kThemeSetToolVma, &themeSetTool_)
                || !resolvePinned(iinknoteHandle, kThemeSetSizeIndexSymbol,
                    kThemeSetSizeIndexVma, &themeSetSizeIndex_)
                || !resolvePinned(iinknoteHandle, kThemeSetColorIndexSymbol,
                    kThemeSetColorIndexVma, &themeSetColorIndex_)) {
            themeSetTool_ = nullptr;
            themeSetSizeIndex_ = nullptr;
            themeSetColorIndex_ = nullptr;
            trace("agent-bridge: pen theme setters unavailable");
        }
        resolveStylusManager();
        resolveQueries(iinknoteHandle);

        timer_ = new QTimer(this);
        timer_->setSingleShot(false);
        QObject::connect(timer_, &QTimer::timeout, [this]() { tick(); });

        watcher_ = new QFileSystemWatcher(this);
        if (!watcher_->addPath(QLatin1String(kInbox)))
            return false;
        QObject::connect(
            watcher_, &QFileSystemWatcher::directoryChanged,
            [this](QString const&) { drainInbox(); });
        return true;
    }

protected:
    // Installed on the application only while a stroke job runs. Real input
    // (finger, pen, key) ends the job at once so the user always wins.
    bool eventFilter(QObject*, QEvent* event) override {
        if (!job_.active || sending_ || !event)
            return false;
        switch (event->type()) {
        case QEvent::TouchBegin:
        case QEvent::TabletPress:
        case QEvent::TabletEnterProximity:
        case QEvent::MouseButtonPress:
        case QEvent::KeyPress:
            if (event->spontaneous()) {
                closeOpenStroke();
                job_.cancelRequested = true;
                job_.cancelReason = QLatin1String("user-input");
            }
            break;
        default:
            break;
        }
        return false;
    }

private:
    static void removeAll(QDir const& directory) {
        QStringList const names = directory.entryList(QDir::Files);
        for (int i = 0; i < names.size(); ++i)
            QFile::remove(directory.filePath(names.at(i)));
    }

    void resolveStylusManager() {
        void* const instance =
            dlsym(RTLD_DEFAULT, kStylusManagerInstanceSymbol);
        void* const tool = dlsym(RTLD_DEFAULT, kStylusManagerToolSymbol);
        if (!instance || !tool) {
            trace("agent-bridge: StylusManager symbols missing");
            return;
        }
        void const* const code = reinterpret_cast<void const*>(
            reinterpret_cast<uintptr_t>(tool) & ~uintptr_t(1));
        if (std::memcmp(code, kStylusManagerToolCode,
                sizeof(kStylusManagerToolCode)) != 0) {
            trace("agent-bridge: StylusManager::tool code mismatch");
            return;
        }
        union {
            void* pointer;
            StylusManagerInstance function;
        } instanceConverter;
        instanceConverter.pointer = instance;
        union {
            void* pointer;
            StylusManagerTool function;
        } toolConverter;
        toolConverter.pointer = tool;
        void* const manager = instanceConverter.function();
        if (!manager) {
            trace("agent-bridge: no StylusManager instance");
            return;
        }
        stylusManager_ = manager;
        stylusManagerTool_ = toolConverter.function;
    }

    void resolveQueries(void* iinknoteHandle) {
        void* const iink = dlopen("libiink.so", RTLD_LAZY | RTLD_NOLOAD);
        if (iink) {
            if (!api_.editorGetPart || !api_.partGetPage
                    || !api_.pageDestructor || !api_.managedObjectDestructor
                    || !resolvePinned(iink, kPageInkSymbol,
                        kPageInkVma, &pageInk_)
                    || !resolvePinned(iink, kInkStrokeCountSymbol,
                        kInkStrokeCountVma, &inkStrokeCount_)
                    || !resolvePinned(iink, kEngineErrorDestructorSymbol,
                        kEngineErrorDestructorVma, &engineErrorDestructor_)) {
                pageInk_ = nullptr;
                inkStrokeCount_ = nullptr;
                engineErrorDestructor_ = nullptr;
                trace("agent-bridge: stroke count unavailable");
            }
            if (!resolvePinned(iink, kEditorIsIdleSymbol,
                    kEditorIsIdleVma, &editorIsIdle_)) {
                editorIsIdle_ = nullptr;
                trace("agent-bridge: idle query unavailable");
            }
            selection_.resolve(api_, iink);
        }
        content_.resolve(api_, iink, iinknoteHandle);
        if (!resolvePinned(iinknoteHandle, kSwipePageSymbol,
                    kSwipePageVma, &swipePage_)
                || !resolvePinned(iinknoteHandle, kScrollValueSymbol,
                    kScrollValueVma, &scrollValue_)
                || !resolvePinned(iinknoteHandle, kScrollMaximumSymbol,
                    kScrollMaximumVma, &scrollMaximum_)) {
            swipePage_ = nullptr;
            scrollValue_ = nullptr;
            scrollMaximum_ = nullptr;
            trace("agent-bridge: page turns unavailable");
        }
    }

    // Number of ink strokes on the showing page (all layers), or -1. This is
    // the notebook's own data, so it tells whether a stroke really landed.
    int inkStrokes(QWidget* notebook) const {
        if (!pageInk_ || !notebook)
            return -1;
        void* const editor = notebook_widget::notePadEditor(notebook);
        if (!editor)
            return -1;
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
        struct InkBox {
            void* reference[4];
            FirmwareApi& api;
            bool constructed;
            explicit InkBox(FirmwareApi& api_) : api(api_), constructed(false) {
                std::memset(reference, 0, sizeof(reference));
            }
            ~InkBox() {
                if (constructed)
                    api.managedObjectDestructor(reference);
            }
        };
        try {
            SharedPart const part = api_.editorGetPart(editor);
            if (!part)
                return -1;
            PageBox page(api_);
            api_.partGetPage(page.bytes, part.get());
            page.constructed = true;
            InkBox ink(api_);
            pageInk_(ink.reference, page.bytes);
            ink.constructed = true;
            if (!ink.reference[0])
                return -1;
            struct {
                unsigned char ok;
                int value;
                void* error[6];
            } result;
            std::memset(&result, 0, sizeof(result));
            inkStrokeCount_(&result, ink.reference);
            bool const ok = result.ok != 0;
            int const value = result.value;
            engineErrorDestructor_(result.error);
            return ok && value >= 0 ? value : -1;
        } catch (...) {
            return -1;
        }
    }

    // 1 idle, 0 busy, -1 unknown.
    int engineIdle(QWidget* notebook) const {
        if (!editorIsIdle_ || !notebook)
            return -1;
        void* const editor = notebook_widget::notePadEditor(notebook);
        if (!editor)
            return -1;
        try {
            return editorIsIdle_(editor) ? 1 : 0;
        } catch (...) {
            return -1;
        }
    }

    // Page turns, layer changes and history steps are refused while the
    // engine is still working (for example on a long run of erasures). On
    // 2026-12-01 the Kobo rebooted during a page turn requested right after
    // 1,963 undo steps and 1,963 eraser strokes; the engine was still busy.
    // The cause was not confirmed, so the bridge simply does not go there.
    bool engineBusy(QWidget* notebook) const {
        return engineIdle(notebook) == 0;
    }

    bool pageInfo(QWidget* notebook, int* index, int* count) const {
        return services_.pageInfo && services_.pageInfo(notebook, index, count)
            && *count > 0 && *index >= 0 && *index < *count;
    }

    // -1 when the physical pen state cannot be read.
    int stylusTool() const {
        if (!stylusManager_ || !stylusManagerTool_)
            return -1;
        return stylusManagerTool_(stylusManager_);
    }

    // The notebook that is open and visible, or null with a reason.
    QWidget* openNotebook(QString* reason) const {
        QWidget* const notebook = notebooks_.activeNotebook.data();
        if (!notebooks_.actionsReady || !api_.notePadActiveTool) {
            *reason = QLatin1String("plugin-not-ready");
            return nullptr;
        }
        if (!notebook || !notebook_widget::isNotebookWidget(notebook)
                || !notebook->isVisible() || !notebook->isEnabled()
                || !notebook_widget::notePadEditor(notebook)
                || !notebook_widget::notePadEditorControl(notebook)) {
            *reason = QLatin1String("no-open-notebook");
            return nullptr;
        }
        return notebook;
    }

    static bool menuOpen() {
        return QApplication::activePopupWidget()
            || QApplication::activeModalWidget();
    }

    // The open notebook, provided nothing (a menu, a dialog) sits on top of
    // it. Every action that changes the page or the tool requires this.
    QWidget* usableNotebook(QString* reason) const {
        QWidget* const notebook = openNotebook(reason);
        if (notebook && menuOpen()) {
            *reason = QLatin1String("menu-or-dialog-open");
            return nullptr;
        }
        return notebook;
    }

    // "78 OF 82": the page indicator Nickel shows under the page.
    QString pageLabel(QWidget* notebook) const {
        QWidget* const window = notebook->window();
        if (!window)
            return QString();
        QList<QLabel*> const labels = window->findChildren<QLabel*>();
        for (int i = 0; i < labels.size(); ++i) {
            QLabel* const label = labels.at(i);
            if (!label || !label->metaObject() || !label->isVisible()
                    || std::strcmp(label->metaObject()->className(),
                        "MetaDataLabel") != 0) {
                continue;
            }
            QString const text = label->text();
            if (text.contains(QLatin1String(" OF "), Qt::CaseInsensitive))
                return text;
        }
        return QString();
    }

    QRect pageRect(QWidget* notebook) const {
        QWidget* const editor = findEditorWidget(notebook);
        QWidget* const surface = editor ? editor : notebook;
        return QRect(surface->mapToGlobal(QPoint(0, 0)), surface->size());
    }

    QJsonObject statusJson() const {
        QJsonObject status;
        status.insert(QLatin1String("protocol"), kProtocolVersion);
        status.insert(QLatin1String("busy"), job_.active);
        QString reason;
        QWidget* const notebook = openNotebook(&reason);
        status.insert(QLatin1String("notebook"), notebook != nullptr);
        if (!notebook) {
            status.insert(QLatin1String("reason"), reason);
            return status;
        }
        status.insert(QLatin1String("menu_open"), menuOpen());
        status.insert(QLatin1String("page_label"), pageLabel(notebook));
        int pageIndex = -1;
        int pageCount = 0;
        if (!job_.down && pageInfo(notebook, &pageIndex, &pageCount)) {
            status.insert(QLatin1String("page_number"), pageIndex + 1);
            status.insert(QLatin1String("page_count"), pageCount);
        }
        // The engine is never queried in the middle of a stroke.
        int const ink = job_.down ? -1 : inkStrokes(notebook);
        if (ink >= 0)
            status.insert(QLatin1String("ink_strokes"), ink);
        int const idle = job_.down ? -1 : engineIdle(notebook);
        if (idle >= 0)
            status.insert(QLatin1String("engine_idle"), idle == 1);
        QJsonObject can;
        can.insert(QLatin1String("ink_count"), pageInk_ != nullptr);
        can.insert(QLatin1String("idle"), editorIsIdle_ != nullptr);
        can.insert(QLatin1String("pages"),
            swipePage_ != nullptr && services_.pageInfo != nullptr);
        can.insert(QLatin1String("layers"), services_.listLayers != nullptr);
        can.insert(QLatin1String("save"), services_.save != nullptr);
        can.insert(QLatin1String("page_edit"),
            services_.duplicatePage != nullptr
            && services_.movePage != nullptr);
        can.insert(QLatin1String("layer_delete"),
            services_.deleteActiveLayer != nullptr);
        can.insert(QLatin1String("layer_rename"),
            services_.renameLayer != nullptr);
        can.insert(QLatin1String("backgrounds"),
            services_.setBackground != nullptr);
        can.insert(QLatin1String("add_image"),
            services_.installImage != nullptr
            && services_.setBackground != nullptr);
        can.insert(QLatin1String("notebook_template"),
            services_.notebookTemplateHooksReady != nullptr
            && services_.notebookTemplateHooksReady());
        agent_content::Capabilities const conCap = content_.capabilities();
        can.insert(QLatin1String("read_strokes"), conCap.readStrokes);
        can.insert(QLatin1String("read_text"), conCap.exportText);
        can.insert(QLatin1String("menu"), conCap.noteMenu);
        can.insert(QLatin1String("close"),
            conCap.close && services_.save != nullptr);
        can.insert(QLatin1String("page_clear"), conCap.clearPage);
        can.insert(QLatin1String("page_delete"), conCap.deletePage);
        agent_selection::Capabilities const selCap = selection_.capabilities();
        can.insert(QLatin1String("selection"), selCap.selection);
        can.insert(QLatin1String("selection_transform"), selCap.transform);
        can.insert(QLatin1String("selection_erase"), selCap.erase);
        can.insert(QLatin1String("selection_copy_paste"), selCap.copyPaste);
        can.insert(QLatin1String("selection_duplicate"), selCap.duplicate);
        can.insert(QLatin1String("selection_style"), selCap.style);
        can.insert(QLatin1String("selection_convert"), selCap.convert);
        if (services_.background && !job_.down) {
            status.insert(QLatin1String("background"),
                services_.background(notebook));
        }
        if (services_.notebookTemplate && !job_.down) {
            status.insert(QLatin1String("notebook_template"),
                services_.notebookTemplate(notebook));
        }
        if (services_.cleanBaseTemplate && !job_.down) {
            status.insert(QLatin1String("base_template"),
                services_.cleanBaseTemplate(notebook));
        }
        status.insert(QLatin1String("can"), can);
        if (api_.widgetFilePath) {
            try {
                QString const path = api_.widgetFilePath(notebook);
                status.insert(QLatin1String("file"), path);
                // False after a failed engine save, which leaves the
                // notebook as "<name>.nebo~" (2026-12-07).
                status.insert(QLatin1String("file_present"),
                    QFileInfo(path).isFile());
            } catch (...) {
            }
        }
        QRect const page = pageRect(notebook);
        QJsonObject pageObject;
        pageObject.insert(QLatin1String("x"), page.x());
        pageObject.insert(QLatin1String("y"), page.y());
        pageObject.insert(QLatin1String("w"), page.width());
        pageObject.insert(QLatin1String("h"), page.height());
        status.insert(QLatin1String("page"), pageObject);
        QRect const window = notebook->window()->geometry();
        QJsonObject screenObject;
        screenObject.insert(QLatin1String("w"), window.width());
        screenObject.insert(QLatin1String("h"), window.height());
        status.insert(QLatin1String("screen"), screenObject);
        status.insert(QLatin1String("editor_widget"),
            findEditorWidget(notebook) != nullptr);

        status.insert(QLatin1String("active_tool"),
            api_.notePadActiveTool(notebook));
        status.insert(QLatin1String("user_tool"),
            readField<int>(notebook, UserSelectedToolOffset));
        status.insert(QLatin1String("eraser_tool"),
            readField<int>(notebook, SavedEraserToolOffset));
        status.insert(QLatin1String("stylus_tool"), stylusTool());
        status.insert(QLatin1String("last_stylus_tool"),
            readField<int>(notebook, LastStylusToolOffset));
        status.insert(QLatin1String("pen"), themeJson(
            readField<ToolTheme>(notebook, PenThemeOffset)));
        status.insert(QLatin1String("highlighter"), themeJson(
            readField<ToolTheme>(notebook, HighlighterThemeOffset)));

        QObject* const toolBar = findToolBar(notebook);
        status.insert(QLatin1String("toolbar"), toolBar != nullptr);
        bool lasso = false;
        if (toolBar) {
            QWidget* const button =
                toolBar->findChild<QWidget*>(QLatin1String("lasso"));
            lasso = button && !button->isHidden();
        }
        status.insert(QLatin1String("lasso_available"), lasso);
        status.insert(QLatin1String("theme_setters"),
            themeSetTool_ != nullptr);
        return status;
    }

    void reply(QString const& id, QJsonObject response) {
        response.insert(QLatin1String("id"), id);
        QByteArray const bytes =
            QJsonDocument(response).toJson(QJsonDocument::Compact);
        QString const finalPath =
            QLatin1String(kOutbox) + QLatin1Char('/') + id
            + QLatin1String(".json");
        QString const temporaryPath = finalPath + QLatin1String(".tmp");
        QFile file(temporaryPath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return;
        file.write(bytes);
        file.close();
        QFile::remove(finalPath);
        QFile::rename(temporaryPath, finalPath);
    }

    void replyError(QString const& id, char const* error,
            QString const& detail = QString()) {
        QJsonObject response;
        response.insert(QLatin1String("ok"), false);
        response.insert(QLatin1String("error"), QLatin1String(error));
        if (!detail.isEmpty())
            response.insert(QLatin1String("detail"), detail);
        response.insert(QLatin1String("status"), statusJson());
        reply(id, response);
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" error=") + QLatin1String(error));
    }

    void replyOk(QString const& id, QJsonObject response = QJsonObject()) {
        response.insert(QLatin1String("ok"), true);
        response.insert(QLatin1String("status"), statusJson());
        reply(id, response);
    }

    void drainInbox() {
        QDir const inbox((QLatin1String(kInbox)));
        QStringList const names = inbox.entryList(
            QStringList(QLatin1String("*.json")), QDir::Files, QDir::Name);
        for (int i = 0; i < names.size(); ++i) {
            QString const path = inbox.filePath(names.at(i));
            QString const id = names.at(i).left(names.at(i).size() - 5);
            QFile file(path);
            QByteArray bytes;
            bool readable = false;
            if (file.open(QIODevice::ReadOnly)
                    && file.size() <= kMaximumRequestBytes) {
                bytes = file.readAll();
                readable = true;
            }
            file.close();
            QFile::remove(path);
            if (!validRequestId(id))
                continue;
            if (!readable) {
                replyError(id, "unreadable-request");
                continue;
            }
            try {
                handle(id, bytes);
            } catch (...) {
                replyError(id, "exception");
            }
        }
    }

    void handle(QString const& id, QByteArray const& bytes) {
        QJsonParseError parseError;
        QJsonDocument const document =
            QJsonDocument::fromJson(bytes, &parseError);
        if (parseError.error != QJsonParseError::NoError
                || !document.isObject()) {
            replyError(id, "bad-json", parseError.errorString());
            return;
        }
        QJsonObject const request = document.object();
        QString const op = request.value(QLatin1String("op")).toString();
        // Every stock save makes Nickel's separate iink process open the
        // same notebook file a moment later, and a save that runs into it
        // can fail and leave the file as "<name>.nebo~" (2026-12-07). So a
        // request that edits pages or layers waits out the last save.
        QString const act = request.value(QLatin1String("action")).toString();
        bool const structural =
            (op == QLatin1String("page") && !act.isEmpty())
            || (op == QLatin1String("layer")
                && (act == QLatin1String("add")
                    || act == QLatin1String("delete")))
            || op == QLatin1String("close");
        bool const saves = structural || op == QLatin1String("save")
            || op == QLatin1String("page")
            || op == QLatin1String("background")
            || op == QLatin1String("add_image");
        if (structural && !job_.active && lastSaveMs_ >= 0) {
            qint64 const since = saveClock_.elapsed() - lastSaveMs_;
            if (since < kSaveSettleMs) {
                replyError(id, "save-settling",
                    QString::number(static_cast<int>(kSaveSettleMs - since)));
                return;
            }
        }
        if (saves && !job_.active) {
            if (lastSaveMs_ < 0)
                saveClock_.start();
            lastSaveMs_ = saveClock_.elapsed();
        }
        if (op == QLatin1String("status")) {
            replyOk(id);
        } else if (op == QLatin1String("cancel")) {
            if (job_.active) {
                closeOpenStroke();
                job_.cancelRequested = true;
                job_.cancelReason = QLatin1String("cancelled");
            }
            replyOk(id);
        } else if (job_.active) {
            replyError(id, "busy");
        } else if (op == QLatin1String("strokes")) {
            startStrokes(id, request);
        } else if (op == QLatin1String("tool")) {
            setTool(id, request);
        } else if (op == QLatin1String("undo")
                || op == QLatin1String("redo")) {
            history(id, request, op == QLatin1String("undo"));
        } else if (op == QLatin1String("save")) {
            save(id);
        } else if (op == QLatin1String("page")
                && request.contains(QLatin1String("action"))) {
            editPage(id, request);
        } else if (op == QLatin1String("page")) {
            turnPage(id, request);
        } else if (op == QLatin1String("layer")) {
            layer(id, request);
        } else if (op == QLatin1String("background")) {
            background(id, request);
        } else if (op == QLatin1String("add_image")) {
            addImage(id, request);
        } else if (op == QLatin1String("selection")) {
            selection(id, request);
        } else if (op == QLatin1String("read")) {
            read(id, request);
        } else if (op == QLatin1String("menu")) {
            menu(id, request);
        } else if (op == QLatin1String("close")) {
            closeNotebook(id);
        } else {
            replyError(id, "unknown-op");
        }
    }

    // ---- tools -----------------------------------------------------------

    bool emitToolUpdated(QObject* toolBar, int tool) {
        if (toolBar->metaObject()->indexOfSignal("toolUpdated(IInkTool)") < 0)
            return false;
        return QMetaObject::invokeMethod(
            toolBar, "toolUpdated", Qt::DirectConnection,
            QGenericArgument("IInkTool", &tool));
    }

    bool emitToolThemeUpdated(QObject* toolBar, ToolTheme* theme) {
        if (toolBar->metaObject()->indexOfSignal(
                "toolThemeUpdated(IInkToolTheme&)") < 0) {
            return false;
        }
        // The signal's parameter is a reference; the meta-call argument slot
        // holds the address of the referenced object.
        return QMetaObject::invokeMethod(
            toolBar, "toolThemeUpdated", Qt::DirectConnection,
            QGenericArgument("IInkToolTheme&", theme));
    }

    void setTool(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        QObject* const toolBar = findToolBar(notebook);
        if (!toolBar) {
            replyError(id, "no-toolbar");
            return;
        }
        int const tool = request.value(QLatin1String("tool")).toInt(0);
        if (tool < ObjectEraserTool || tool > LassoTool) {
            replyError(id, "bad-tool");
            return;
        }
        bool const hasSize = request.contains(QLatin1String("size_index"));
        bool const hasColor = request.contains(QLatin1String("color_index"));
        int const sizeIndex =
            request.value(QLatin1String("size_index")).toInt(-1);
        int const colorIndex =
            request.value(QLatin1String("color_index")).toInt(-1);
        if ((hasSize && (sizeIndex < 0 || sizeIndex > 4))
                || (hasColor && (colorIndex < 0 || colorIndex > 4))) {
            replyError(id, "bad-theme-index");
            return;
        }

        bool const themed = tool >= HighlighterTool && tool <= LastPenTool;
        if (!themed && (hasSize || hasColor)) {
            replyError(id, "tool-has-no-theme");
            return;
        }
        if (tool == LassoTool) {
            QWidget* const button =
                toolBar->findChild<QWidget*>(QLatin1String("lasso"));
            if (!button || button->isHidden()) {
                replyError(id, "no-lasso");
                return;
            }
        }

        bool sent = false;
        if (themed) {
            if (!themeSetTool_) {
                replyError(id, "theme-setters-unavailable");
                return;
            }
            // setToolTheme (ELF 0x62200) files a theme under the pen or the
            // highlighter depending on the tool that is active when it
            // arrives. Cross between the two families with the plain tool
            // signal first, exactly as the stock toolbar buttons do, so a
            // theme is never stored in the other family's slot.
            bool const highlighter = tool == HighlighterTool;
            bool const highlighting =
                api_.notePadActiveTool(notebook) == HighlighterTool;
            sent = true;
            if (highlighter != highlighting)
                sent = emitToolUpdated(toolBar, tool);
            if (sent && (!highlighter || hasSize || hasColor)) {
                // Start from the theme the notebook holds for that family,
                // so an omitted size or shade keeps the user's choice.
                ToolTheme theme = readField<ToolTheme>(
                    notebook,
                    highlighter ? HighlighterThemeOffset : PenThemeOffset);
                themeSetTool_(&theme, tool);
                if (hasSize)
                    themeSetSizeIndex_(&theme, sizeIndex);
                if (hasColor)
                    themeSetColorIndex_(&theme, colorIndex);
                sent = emitToolThemeUpdated(toolBar, &theme);
            }
        } else {
            sent = emitToolUpdated(toolBar, tool);
        }
        if (!sent) {
            replyError(id, "toolbar-signal-unavailable");
            return;
        }
        int const active = api_.notePadActiveTool(notebook);
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" tool requested=") + QString::number(tool)
            + QLatin1String(" active=") + QString::number(active));
        if (active != tool) {
            replyError(id, "tool-not-applied");
            return;
        }
        replyOk(id);
    }

    void history(QString const& id, QJsonObject const& request, bool undo) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        IInkNotePadHistoryAction const action =
            undo ? api_.notePadUndo : api_.notePadRedo;
        if (!action) {
            replyError(id, "history-unavailable");
            return;
        }
        int count = request.value(QLatin1String("count")).toInt(1);
        if (count < 1 || count > 500) {
            replyError(id, "bad-count");
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        for (int i = 0; i < count; ++i)
            action(notebook);
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(undo ? " undo x" : " redo x")
            + QString::number(count));
        QJsonObject response;
        response.insert(QLatin1String("count"), count);
        replyOk(id, response);
    }

    // ---- pages -----------------------------------------------------------

    // {"op":"page","to":"next"|"prev"|N} with N a page number from 1.
    void turnPage(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        int index = -1;
        int count = 0;
        if (!swipePage_ || !pageInfo(notebook, &index, &count)) {
            replyError(id, "unavailable", QLatin1String("pages"));
            return;
        }
        QJsonValue const to = request.value(QLatin1String("to"));
        int target = -1;
        if (to.isString() && to.toString() == QLatin1String("next"))
            target = index + 1;
        else if (to.isString() && to.toString() == QLatin1String("prev"))
            target = index - 1;
        else if (to.isDouble())
            target = to.toInt(0) - 1;
        else {
            replyError(id, "bad-page");
            return;
        }
        if (target < 0 || target >= count) {
            replyError(id, "no-such-page",
                QString::number(target + 1) + QLatin1String(" of ")
                + QString::number(count));
            return;
        }
        int const steps = target > index ? target - index : index - target;
        if (steps > 1) {
            // A jump relies on the scroll value being the page index. Check
            // that on the live widget rather than assume it.
            if (scrollValue_(notebook) != index
                    || scrollMaximum_(notebook) != count - 1) {
                replyError(id, "unavailable",
                    QLatin1String("page-jump scroll=")
                    + QString::number(scrollValue_(notebook))
                    + QLatin1Char('/')
                    + QString::number(scrollMaximum_(notebook)));
                return;
            }
        }
        // Logged before the call: if the turn never returns, the log says
        // the stock page turn was reached.
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" page ") + QString::number(index + 1)
            + QLatin1String(" -> ") + QString::number(target + 1));
        if (steps > 0)
            swipePage_(notebook, target < index, steps);
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" page turn returned"));
        QJsonObject response;
        response.insert(QLatin1String("from"), index + 1);
        response.insert(QLatin1String("to"), target + 1);
        replyOk(id, response);
    }

    // {"op":"save"}: write the open notebook to its file now.
    void save(QString const& id) {
        QString reason;
        QWidget* const notebook = openNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (!services_.save) {
            replyError(id, "unavailable", QLatin1String("save"));
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        QString error;
        trace(QLatin1String("agent-bridge: ") + id + QLatin1String(" save"));
        if (!services_.save(notebook, &error)) {
            replyError(id, "save-failed", error);
            return;
        }
        replyOk(id);
    }

    // {"op":"page","action":"duplicate"}
    // {"op":"page","action":"move","to":N} with N a page number from 1.
    // Both act on the showing page through the plugin's page code, which
    // saves, backs the notebook up, and then changes it.
    void editPage(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        QString const action =
            request.value(QLatin1String("action")).toString();
        bool const destructive = action == QLatin1String("clear")
            || action == QLatin1String("delete");
        if (!destructive
                && (!services_.duplicatePage || !services_.movePage)) {
            replyError(id, "unavailable", QLatin1String("page-edit"));
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        int index = -1;
        int count = 0;
        if (!pageInfo(notebook, &index, &count)) {
            replyError(id, "unavailable", QLatin1String("pages"));
            return;
        }
        if (destructive) {
            destroyPage(id, request, notebook, index, count,
                action == QLatin1String("delete"));
            return;
        }
        QString error;
        QJsonObject response;
        response.insert(QLatin1String("from"), index + 1);
        if (action == QLatin1String("duplicate")) {
            trace(QLatin1String("agent-bridge: ") + id
                + QLatin1String(" page duplicate ")
                + QString::number(index + 1));
            if (!services_.duplicatePage(notebook, &error)) {
                replyError(id, "page-failed", error);
                return;
            }
        } else if (action == QLatin1String("move")) {
            int const target =
                request.value(QLatin1String("to")).toInt(0) - 1;
            if (target < 0 || target >= count) {
                replyError(id, "no-such-page",
                    QString::number(target + 1) + QLatin1String(" of ")
                    + QString::number(count));
                return;
            }
            trace(QLatin1String("agent-bridge: ") + id
                + QLatin1String(" page move ") + QString::number(index + 1)
                + QLatin1String(" -> ") + QString::number(target + 1));
            if (!services_.movePage(notebook, target, &error)) {
                replyError(id, "page-failed", error);
                return;
            }
            response.insert(QLatin1String("to"), target + 1);
        } else {
            replyError(id, "bad-page-action");
            return;
        }
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" page edit returned"));
        replyOk(id, response);
    }

    // {"op":"page","action":"clear"|"delete","confirm":true}
    // Destructive, so `confirm` must be true. The notebook is saved and
    // backed up first, and the reply names the backup.
    void destroyPage(QString const& id, QJsonObject const& request,
            QWidget* notebook, int index, int count, bool deleting) {
        agent_content::Capabilities const cap = content_.capabilities();
        if (deleting ? !cap.deletePage : !cap.clearPage) {
            replyError(id, "unavailable",
                QLatin1String(deleting ? "page-delete" : "page-clear"));
            return;
        }
        if (!request.value(QLatin1String("confirm")).toBool(false)) {
            replyError(id, "confirm-required");
            return;
        }
        if (deleting && count < 2) {
            replyError(id, "last-page");
            return;
        }
        int const inkBefore = inkStrokes(notebook);
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(deleting ? " page delete " : " page clear ")
            + QString::number(index + 1) + QLatin1String(" of ")
            + QString::number(count) + QLatin1String(" ink=")
            + QString::number(inkBefore));
        QString backupPath;
        QString error;
        bool const ok = deleting
            ? content_.deletePage(
                api_, notebook, pageBackupRoot(), &backupPath, &error)
            : content_.clearPage(
                api_, notebook, pageBackupRoot(), &backupPath, &error);
        if (!ok) {
            replyError(id, "page-failed", error);
            return;
        }
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" page edit returned"));
        QJsonObject response;
        response.insert(QLatin1String("from"), index + 1);
        response.insert(QLatin1String("backup"), backupPath);
        if (inkBefore >= 0)
            response.insert(QLatin1String("ink_before"), inkBefore);
        replyOk(id, response);
    }

    struct ProbeContext {
        Bridge* bridge;
        QWidget* notebook;
    };
    static bool probeAnchors(void* context, std::vector<float>* anchors) {
        ProbeContext* const c = static_cast<ProbeContext*>(context);
        return c->bridge->content_.strokeAnchors(
            c->bridge->api_, c->notebook,
            c->bridge->inkStrokes(c->notebook), anchors);
    }

    // {"op":"read","what":"strokes"|"text"|"jiix", ...}: the showing page's
    // content, read from the engine. Changes nothing.
    void read(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = openNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        QString const what =
            request.value(QLatin1String("what")).toString();
        QJsonObject response;
        QString errorCode;
        QString errorDetail;
        bool ok = false;
        if (what == QLatin1String("strokes")) {
            ok = content_.readStrokes(
                api_, notebook, pageRect(notebook).topLeft(),
                inkStrokes(notebook), request,
                &response, &errorCode, &errorDetail);
        } else if (what == QLatin1String("text")
                || what == QLatin1String("jiix")
                || what == QLatin1String("html")
                || what == QLatin1String("svg")) {
            ok = content_.exportText(
                api_, notebook, request,
                &response, &errorCode, &errorDetail);
        } else {
            replyError(id, "bad-read");
            return;
        }
        if (!ok) {
            QByteArray const codeBytes = errorCode.toUtf8();
            replyError(id,
                codeBytes.isEmpty() ? "read-failed" : codeBytes.constData(),
                errorDetail);
            return;
        }
        replyOk(id, response);
    }

    // {"op":"menu","show":true|false}: the notebook's toolbar and scrubber.
    void menu(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (!request.value(QLatin1String("show")).isBool()) {
            replyError(id, "bad-menu");
            return;
        }
        QString error;
        if (!content_.setNoteMenu(notebook,
                request.value(QLatin1String("show")).toBool(), &error)) {
            replyError(id, "unavailable", error);
            return;
        }
        replyOk(id);
    }

    // {"op":"close"}: save, then leave the notebook as its Back button does.
    void closeNotebook(QString const& id) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        trace(QLatin1String("agent-bridge: ") + id + QLatin1String(" close"));
        QString error;
        if (!content_.close(api_, notebook, this, &error)) {
            replyError(id, "unavailable", error);
            return;
        }
        replyOk(id);
    }

    // ---- layers ----------------------------------------------------------

    bool layersJson(QWidget* notebook, QJsonObject* response, QString* error,
            QVector<Layer>* listed = nullptr) {
        QVector<Layer> layers;
        QString activeId;
        if (!services_.listLayers(notebook, &layers, &activeId, error))
            return false;
        QJsonArray array;
        for (int i = 0; i < layers.size(); ++i) {
            QJsonObject entry;
            entry.insert(QLatin1String("number"), i + 1);
            entry.insert(QLatin1String("name"), layers.at(i).name);
            entry.insert(QLatin1String("id"), layers.at(i).id);
            entry.insert(QLatin1String("active"),
                layers.at(i).id == activeId);
            array.append(entry);
            if (layers.at(i).id == activeId)
                response->insert(QLatin1String("active"), i + 1);
        }
        response->insert(QLatin1String("layers"), array);
        if (listed)
            *listed = layers;
        return true;
    }

    // {"op":"layer","action":"list"|"add"|"select","layer":N} with N the
    // layer's number from the bottom (1 is the page's own layer).
    void layer(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (!services_.listLayers || !services_.addLayer
                || !services_.selectLayer) {
            replyError(id, "unavailable", QLatin1String("layers"));
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        QString const action =
            request.value(QLatin1String("action")).toString();
        QString error;
        QJsonObject response;
        if (action == QLatin1String("add")) {
            if (!services_.addLayer(notebook, &error)) {
                replyError(id, "layer-failed", error);
                return;
            }
        } else if (action == QLatin1String("select")) {
            QVector<Layer> layers;
            QJsonObject before;
            if (!layersJson(notebook, &before, &error, &layers)) {
                replyError(id, "layer-failed", error);
                return;
            }
            int const number = request.value(QLatin1String("layer")).toInt(0);
            if (number < 1 || number > layers.size()) {
                replyError(id, "no-such-layer",
                    QString::number(number) + QLatin1String(" of ")
                    + QString::number(layers.size()));
                return;
            }
            if (!services_.selectLayer(
                    notebook, layers.at(number - 1).id, &error)) {
                replyError(id, "layer-failed", error);
                return;
            }
        } else if (action == QLatin1String("rename")) {
            QVector<Layer> layers;
            QJsonObject before;
            if (!services_.renameLayer) {
                replyError(id, "unavailable", QLatin1String("layer-rename"));
                return;
            }
            if (!layersJson(notebook, &before, &error, &layers)) {
                replyError(id, "layer-failed", error);
                return;
            }
            int const number = request.value(QLatin1String("layer")).toInt(0);
            if (number < 1 || number > layers.size()) {
                replyError(id, "no-such-layer",
                    QString::number(number) + QLatin1String(" of ")
                    + QString::number(layers.size()));
                return;
            }
            if (!services_.renameLayer(
                    notebook, layers.at(number - 1).id,
                    request.value(QLatin1String("name")).toString(),
                    &error)) {
                replyError(id, "layer-failed", error);
                return;
            }
        } else if (action == QLatin1String("delete")) {
            // Deletes the ACTIVE added layer and all ink on it. The caller
            // states the layer number it means and confirms; a mismatch or a
            // missing confirmation changes nothing.
            QVector<Layer> layers;
            QJsonObject before;
            if (!services_.deleteActiveLayer) {
                replyError(id, "unavailable", QLatin1String("layer-delete"));
                return;
            }
            if (!request.value(QLatin1String("confirm")).toBool(false)) {
                replyError(id, "confirm-required");
                return;
            }
            if (!layersJson(notebook, &before, &error, &layers)) {
                replyError(id, "layer-failed", error);
                return;
            }
            int const number = request.value(QLatin1String("layer")).toInt(0);
            if (number < 2 || number > layers.size()
                    || before.value(QLatin1String("active")).toInt(0)
                        != number) {
                replyError(id, "layer-not-active",
                    QLatin1String("select the layer first; active=")
                    + QString::number(
                        before.value(QLatin1String("active")).toInt(0)));
                return;
            }
            trace(QLatin1String("agent-bridge: ") + id
                + QLatin1String(" layer delete ") + QString::number(number));
            if (!services_.deleteActiveLayer(notebook, &error)) {
                replyError(id, "layer-failed", error);
                return;
            }
        } else if (action != QLatin1String("list")) {
            replyError(id, "bad-layer-action");
            return;
        }
        if (!layersJson(notebook, &response, &error)) {
            replyError(id, "layer-failed", error);
            return;
        }
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" layer ") + action);
        replyOk(id, response);
    }

    // ---- page template (separate from added images) ----------------------

    // {"op":"background","action":"list"}
    // {"op":"background","id":"<template id>","propagate":true}
    // Changes the showing page's template. By default (`propagate: true`)
    // also updates the notebook's defined template for newly created pages.
    void background(QString const& id, QJsonObject const& request) {
        if (!services_.setBackground
                || !services_.backgroundIds || !services_.background) {
            replyError(id, "unavailable", QLatin1String("backgrounds"));
            return;
        }
        QStringList const known = services_.backgroundIds();
        if (request.value(QLatin1String("action")).toString()
                == QLatin1String("list")) {
            QJsonArray papers;
            QJsonArray templateList;
            QJsonArray pictures;
            for (int i = 0; i < known.size(); ++i) {
                QString const& entry = known.at(i);
                papers.append(entry);
                if (templates::agentBackgroundId(entry)) {
                    pictures.append(entry);
                } else if (!entry.startsWith(QLatin1String("Custom_Cover_"))) {
                    templateList.append(entry);
                }
            }
            QJsonObject response;
            response.insert(QLatin1String("templates"), templateList);
            response.insert(QLatin1String("pictures"), pictures);
            response.insert(QLatin1String("papers"), papers);
            replyOk(id, response);
            return;
        }
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        if (request.contains(QLatin1String("image"))) {
            replyError(id, "bad-background",
                QLatin1String("use add_image to add an image over the page background"));
            return;
        }
        QString const paper = request.value(QLatin1String("id")).toString();
        if (paper.isEmpty() || paper.size() > 64) {
            replyError(id, "bad-background");
            return;
        }
        if (templates::agentBackgroundId(paper)
                || paper.startsWith(QLatin1String("Custom_Cover_"))) {
            replyError(id, "bad-background",
                QLatin1String("background is for templates only; use add_image for page images"));
            return;
        }
        if (paper != QLatin1String("None") && !known.contains(paper)) {
            replyError(id, "unknown-background", paper);
            return;
        }
        bool const propagate =
            request.value(QLatin1String("propagate")).toBool(true);
        QString const previous = services_.background(notebook);
        QString error;
        if (!services_.setBackground(notebook, paper, propagate, &error)) {
            replyError(id, "background-failed", error);
            return;
        }
        QString const definedTemplate = services_.notebookTemplate
            ? services_.notebookTemplate(notebook) : QString();
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" background ") + previous
            + QLatin1String(" -> ") + paper
            + QLatin1String(" propagate=")
            + (propagate ? QLatin1String("yes") : QLatin1String("no")));
        QJsonObject response;
        response.insert(QLatin1String("previous"), previous);
        response.insert(QLatin1String("background"), paper);
        response.insert(QLatin1String("notebook_template"), definedTemplate);
        response.insert(QLatin1String("propagated"), propagate);
        replyOk(id, response);
    }

    // ---- page images (composited over the current background) ------------

    // {"op":"add_image","action":"list"}
    // {"op":"add_image","action":"clear"}
    // {"op":"add_image","id":"Agent_<12 hex>","propagate":false}
    // {"op":"add_image","id":"Agent_<12 hex>","image":"<name>","fit":"contain",
    //  "box":[x,y,w,h],"blend":"over","replace":false,"propagate":false}
    // Composites the uploaded image over the showing page's background (or
    // over the notebook's clean template when `replace: true`). `propagate`
    // is false by default so newly created pages keep the notebook's defined
    // template instead of inheriting this image.
    void addImage(QString const& id, QJsonObject const& request) {
        if (!services_.setBackground || !services_.installImage
                || !services_.backgroundIds || !services_.background) {
            replyError(id, "unavailable", QLatin1String("add_image"));
            return;
        }
        QStringList const known = services_.backgroundIds();
        QString const action =
            request.value(QLatin1String("action")).toString();
        if (action == QLatin1String("list")) {
            QJsonArray images;
            for (int i = 0; i < known.size(); ++i) {
                if (templates::agentBackgroundId(known.at(i)))
                    images.append(known.at(i));
            }
            QJsonObject response;
            response.insert(QLatin1String("images"), images);
            replyOk(id, response);
            return;
        }
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        if (action == QLatin1String("clear")) {
            QString const previous = services_.background(notebook);
            QString const target = services_.cleanBaseTemplate
                ? services_.cleanBaseTemplate(notebook) : QLatin1String("None");
            QString error;
            if (!services_.setBackground(notebook, target, false, &error)) {
                replyError(id, "image-failed", error);
                return;
            }
            QString const definedTemplate = services_.notebookTemplate
                ? services_.notebookTemplate(notebook) : QString();
            trace(QLatin1String("agent-bridge: ") + id
                + QLatin1String(" add_image clear ") + previous
                + QLatin1String(" -> ") + target);
            QJsonObject response;
            response.insert(QLatin1String("previous"), previous);
            response.insert(QLatin1String("background"), target);
            response.insert(QLatin1String("notebook_template"), definedTemplate);
            response.insert(QLatin1String("propagated"), false);
            replyOk(id, response);
            return;
        }
        if (!action.isEmpty()) {
            replyError(id, "bad-image-action");
            return;
        }

        QString const imageId = request.value(QLatin1String("id")).toString();
        QString const imageFile =
            request.value(QLatin1String("image")).toString();
        if (!templates::agentBackgroundId(imageId)) {
            replyError(id, "bad-image", QLatin1String("id must be Agent_<12 hex>"));
            return;
        }
        bool const propagate =
            request.value(QLatin1String("propagate")).toBool(false);
        bool const replace =
            request.value(QLatin1String("replace")).toBool(false);
        QString const previous = services_.background(notebook);
        QString const baseBg = replace && services_.cleanBaseTemplate
            ? services_.cleanBaseTemplate(notebook)
            : previous;

        QString error;
        if (!imageFile.isEmpty()) {
            if (!validRequestId(QString(imageFile).remove(QLatin1Char('.')))
                    || imageFile.startsWith(QLatin1Char('.'))) {
                replyError(id, "bad-image", QLatin1String("image name"));
                return;
            }
            QRect box(0, 0, 1404, 1872);
            if (request.contains(QLatin1String("box"))) {
                QJsonArray const arr =
                    request.value(QLatin1String("box")).toArray();
                if (arr.size() != 4) {
                    replyError(id, "bad-image",
                        QLatin1String("box must be [x, y, w, h]"));
                    return;
                }
                box = QRect(
                    arr.at(0).toInt(-1),
                    arr.at(1).toInt(-1),
                    arr.at(2).toInt(0),
                    arr.at(3).toInt(0));
            }
            QString const path =
                QLatin1String(kFiles) + QLatin1Char('/') + imageFile;
            bool const installed = services_.installImage(
                path,
                imageId,
                baseBg,
                request.value(QLatin1String("fit"))
                    .toString(QLatin1String("contain")),
                box,
                request.value(QLatin1String("blend"))
                    .toString(QLatin1String("over")),
                &error);
            QFile::remove(path);
            if (!installed) {
                replyError(id, "image-failed", error);
                return;
            }
        } else if (!known.contains(imageId)) {
            replyError(id, "unknown-image", imageId);
            return;
        }
        if (!services_.setBackground(notebook, imageId, propagate, &error)) {
            replyError(id, "image-failed", error);
            return;
        }
        QString const definedTemplate = services_.notebookTemplate
            ? services_.notebookTemplate(notebook) : QString();
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" add_image ") + previous
            + QLatin1String(" -> ") + imageId
            + QLatin1String(" base=") + baseBg
            + QLatin1String(" propagate=")
            + (propagate ? QLatin1String("yes") : QLatin1String("no")));
        QJsonObject response;
        response.insert(QLatin1String("previous"), previous);
        response.insert(QLatin1String("base"), baseBg);
        response.insert(QLatin1String("background"), imageId);
        response.insert(QLatin1String("notebook_template"), definedTemplate);
        response.insert(QLatin1String("propagated"), propagate);
        replyOk(id, response);
    }

    // ---- programmatic selection & editing --------------------------------

    // {"op":"selection","action":"inspect"|"select"|"clear"|"move"|"resize"|
    //  "transform"|"delete"|"erase"|"copy"|"paste"|"duplicate"|"restyle"|
    //  "convert", ...}
    void selection(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (engineBusy(notebook)) {
            replyError(id, "engine-busy");
            return;
        }
        int const inkBefore = inkStrokes(notebook);
        QPoint const origin = pageRect(notebook).topLeft();
        QJsonObject response;
        QString errorCode;
        QString errorDetail;
        ProbeContext probeContext = {this, notebook};
        if (!selection_.execute(
                api_, services_, notebook, origin, request,
                &response, &errorCode, &errorDetail,
                agent_selection::StrokeProbe(
                    &Bridge::probeAnchors, &probeContext))) {
            QByteArray const codeBytes = errorCode.toUtf8();
            replyError(id,
                codeBytes.isEmpty() ? "selection-failed" : codeBytes.constData(),
                errorDetail);
            return;
        }
        int const inkAfter = inkStrokes(notebook);
        QString const selectionAction =
            request.value(QLatin1String("action")).toString();
        if ((selectionAction == QLatin1String("paste")
                    || selectionAction == QLatin1String("duplicate"))
                && inkBefore >= 0 && inkAfter >= 0) {
            // The engine reports nothing; the stroke count is the evidence.
            if (inkAfter <= inkBefore) {
                replyError(id, "nothing-pasted");
                return;
            }
            response.insert(QLatin1String("pasted_strokes"),
                inkAfter - inkBefore);
        }
        if (inkBefore >= 0)
            response.insert(QLatin1String("ink_before"), inkBefore);
        if (inkAfter >= 0)
            response.insert(QLatin1String("ink_after"), inkAfter);
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" selection ")
            + request.value(QLatin1String("action")).toString()
            + QLatin1String(" ink=") + QString::number(inkBefore)
            + QLatin1String("->") + QString::number(inkAfter));
        replyOk(id, response);
    }

    // ---- strokes ---------------------------------------------------------

    // True when a stroke begun now would use `expectedTool`. Mirrors
    // IInkNotePadWidget::stylusTouchBegin, which re-selects a tool whenever
    // the physical pen end differs from the one it saw last.
    // The tool a stroke begun now would use. Mirrors the start of
    // IInkNotePadWidget::stylusTouchBegin (ELF 0x622c2..0x62450): when the
    // physical pen end differs from the one seen last, stock code selects the
    // saved eraser (eraser end), the highlighter (side button), or for the
    // tip the user's tool if that is an eraser, the highlighter or the lasso,
    // and otherwise the pen held in the pen theme.
    int toolAtNextBegin(QWidget* notebook, int stylus) const {
        int const active = api_.notePadActiveTool(notebook);
        if (stylus == readField<int>(notebook, LastStylusToolOffset))
            return active;
        if (stylus == 1)
            return readField<int>(notebook, SavedEraserToolOffset);
        if (stylus == 2)
            return HighlighterTool;
        if (stylus == 0) {
            int const user = readField<int>(notebook, UserSelectedToolOffset);
            if (user == LassoTool || (user >= ObjectEraserTool && user <= HighlighterTool))
                return user;
            return readField<ToolTheme>(notebook, PenThemeOffset).tool;
        }
        return active;
    }

    // True when a stroke begun now would use `expectedTool`.
    bool toolGuard(QWidget* notebook, int expectedTool, QString* detail) const {
        int const stylus = stylusTool();
        if (stylus < 0) {
            *detail = QLatin1String("stylus-state-unreadable");
            return false;
        }
        int const next = toolAtNextBegin(notebook, stylus);
        if (next != expectedTool) {
            *detail = QLatin1String("tool-at-next-stroke=") + QString::number(next)
                + QLatin1String(" expected=") + QString::number(expectedTool)
                + QLatin1String(" stylus=") + QString::number(stylus)
                + QLatin1String(" last-stylus=")
                + QString::number(readField<int>(notebook, LastStylusToolOffset));
            return false;
        }
        return true;
    }

    void startStrokes(QString const& id, QJsonObject const& request) {
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            replyError(id, "not-usable", reason);
            return;
        }
        if (!touchScreen()) {
            replyError(id, "no-touch-device");
            return;
        }
        if (!request.contains(QLatin1String("tool"))) {
            replyError(id, "tool-required");
            return;
        }
        Job job;
        job.id = id;
        job.expectedTool = request.value(QLatin1String("tool")).toInt(0);
        QString detail;
        if (!toolGuard(notebook, job.expectedTool, &detail)) {
            replyError(id, "tool-guard", detail);
            return;
        }
        job.pointIntervalMs =
            request.value(QLatin1String("point_ms")).toInt(4);
        job.strokeGapMs = request.value(QLatin1String("gap_ms")).toInt(80);
        job.batch = request.value(QLatin1String("batch")).toInt(16);
        job.pressure = request.value(QLatin1String("pressure")).toDouble(0.5);
        job.wallGapMs = request.value(QLatin1String("wall_gap_ms")).toInt(0);
        job.waitIdle = request.value(QLatin1String("wait_idle")).toBool(false);
        job.idleTimeoutMs =
            request.value(QLatin1String("idle_timeout_ms")).toInt(1500);
        job.countStrokes =
            request.value(QLatin1String("count")).toBool(false)
            && pageInk_ != nullptr;
        if (job.pointIntervalMs < 1 || job.pointIntervalMs > 100
                || job.strokeGapMs < 1 || job.strokeGapMs > 2000
                || job.batch < 1 || job.batch > 64
                || job.wallGapMs < 0 || job.wallGapMs > 5000
                || job.idleTimeoutMs < 0 || job.idleTimeoutMs > 20000
                || job.pressure < 0.05 || job.pressure > 1.0) {
            replyError(id, "bad-pacing");
            return;
        }

        QRect const page = pageRect(notebook);
        QJsonArray const strokes =
            request.value(QLatin1String("strokes")).toArray();
        if (strokes.isEmpty() || strokes.size() > kMaximumStrokes) {
            replyError(id, "bad-strokes");
            return;
        }
        int total = 0;
        job.strokes.reserve(strokes.size());
        for (int i = 0; i < strokes.size(); ++i) {
            QJsonArray const flat = strokes.at(i).toArray();
            if (flat.isEmpty() || flat.size() % 2 != 0) {
                replyError(id, "bad-stroke", QString::number(i));
                return;
            }
            Stroke stroke;
            stroke.points.reserve(flat.size() / 2);
            for (int j = 0; j < flat.size(); j += 2) {
                QPoint const point(
                    flat.at(j).toInt(-1), flat.at(j + 1).toInt(-1));
                // Whole request or nothing: clipping is the client's job.
                if (!page.contains(point)) {
                    replyError(id, "point-outside-page",
                        QString::number(point.x()) + QLatin1Char(',')
                        + QString::number(point.y()));
                    return;
                }
                stroke.points.append(point);
            }
            total += stroke.points.size();
            if (total > kMaximumPoints) {
                replyError(id, "too-many-points");
                return;
            }
            job.strokes.append(stroke);
        }

        job.active = true;
        job.timestamp = clock_;
        if (job.countStrokes) {
            job.inkBefore = inkStrokes(notebook);
            job.counts.reserve(job.strokes.size());
        }
        job_ = job;
        job_.elapsed.start();
        job_.penUpAt = 0;
        if (!filterInstalled_) {
            QCoreApplication::instance()->installEventFilter(this);
            filterInstalled_ = true;
        }
        trace(QLatin1String("agent-bridge: ") + id
            + QLatin1String(" strokes=") + QString::number(job_.strokes.size())
            + QLatin1String(" points=") + QString::number(total)
            + QLatin1String(" tool=") + QString::number(job_.expectedTool));
        timer_->start(8);
    }

    QTouchDevice const* touchScreen() const {
        QList<QTouchDevice const*> const devices = QTouchDevice::devices();
        for (int i = 0; i < devices.size(); ++i) {
            if (devices.at(i)
                    && devices.at(i)->type() == QTouchDevice::TouchScreen) {
                return devices.at(i);
            }
        }
        return nullptr;
    }

    // One pen sample, delivered the way Nickel delivers the real stylus: a
    // touch event on a TouchScreen device whose point has the Pen flag
    // (GestureMixin::touchEventHasPen), sent to the notebook widget, whose
    // event() routes it to stylusTouchBegin/Update/End.
    bool sendPen(QWidget* notebook, QEvent::Type type, QPoint const& global) {
        QTouchDevice const* const device = touchScreen();
        if (!device)
            return false;
        Qt::TouchPointState const state =
            type == QEvent::TouchBegin ? Qt::TouchPointPressed
            : type == QEvent::TouchEnd ? Qt::TouchPointReleased
            : Qt::TouchPointMoved;
        QPointF const screen(global);
        QPointF const local(notebook->mapFromGlobal(global));
        QTouchEvent::TouchPoint point(0);
        point.setState(state);
        point.setFlags(QTouchEvent::TouchPoint::Pen);
        point.setPos(local);
        point.setScenePos(screen);
        point.setScreenPos(screen);
        point.setStartPos(local);
        point.setStartScenePos(screen);
        point.setStartScreenPos(screen);
        point.setLastPos(local);
        point.setLastScenePos(screen);
        point.setLastScreenPos(screen);
        point.setPressure(type == QEvent::TouchEnd ? 0.0 : job_.pressure);
        QList<QTouchEvent::TouchPoint> points;
        points.append(point);
        QTouchEvent event(type, const_cast<QTouchDevice*>(device),
            Qt::NoModifier, state, points);
        event.setTimestamp(job_.timestamp);
        QWidget* const window = notebook->window();
        if (window && window->windowHandle())
            event.setWindow(window->windowHandle());
        event.setTarget(notebook);
        sending_ = true;
        QCoreApplication::sendEvent(notebook, &event);
        sending_ = false;
        clock_ = job_.timestamp + 1;
        return true;
    }

    // Lifts the pen if a stroke is in progress. Only a TouchEnd closes a
    // stroke (the notebook ignores TouchCancel), so every exit path calls it.
    void closeOpenStroke() {
        if (!job_.down)
            return;
        job_.down = false;
        QWidget* const notebook = notebooks_.activeNotebook.data();
        if (!notebook)
            return;
        job_.timestamp += static_cast<quint32>(job_.pointIntervalMs);
        sendPen(notebook, QEvent::TouchEnd, job_.last);
    }

    void finish(bool ok, char const* error, QString detail) {
        closeOpenStroke();
        timer_->stop();
        if (filterInstalled_) {
            QCoreApplication::instance()->removeEventFilter(this);
            filterInstalled_ = false;
        }
        Job const done = job_;
        job_ = Job();
        clock_ = done.timestamp + 1000;
        QJsonObject response;
        response.insert(QLatin1String("strokes_sent"), done.sentStrokes);
        response.insert(QLatin1String("points_sent"), done.sentPoints);
        response.insert(QLatin1String("strokes_total"), done.strokes.size());
        response.insert(QLatin1String("elapsed_ms"),
            static_cast<double>(done.elapsed.elapsed()));
        if (editorIsIdle_) {
            response.insert(QLatin1String("idle_wait_ms"),
                static_cast<double>(done.idleWaitMs));
            response.insert(QLatin1String("idle_timeouts"),
                done.idleTimeouts);
            response.insert(QLatin1String("busy_at_pen_down"),
                done.busyAtPenDown);
        }
        if (done.countStrokes) {
            QJsonArray counts;
            for (int i = 0; i < done.counts.size(); ++i)
                counts.append(done.counts.at(i));
            response.insert(QLatin1String("ink_before"), done.inkBefore);
            response.insert(QLatin1String("ink_counts"), counts);
        }
        trace(QLatin1String("agent-bridge: ") + done.id
            + QLatin1String(ok ? " done strokes=" : " stopped strokes=")
            + QString::number(done.sentStrokes)
            + QLatin1String(" points=") + QString::number(done.sentPoints)
            + (ok ? QString() : QLatin1String(" error=")
                + QLatin1String(error)));
        if (ok) {
            replyOk(done.id, response);
            return;
        }
        response.insert(QLatin1String("ok"), false);
        response.insert(QLatin1String("error"), QLatin1String(error));
        if (!detail.isEmpty())
            response.insert(QLatin1String("detail"), detail);
        response.insert(QLatin1String("status"), statusJson());
        reply(done.id, response);
    }

    // Pacing between strokes, in real time. Returns false while the next
    // pen-down has to wait; the timer calls again 8 ms later.
    bool readyForPenDown(QWidget* notebook) {
        qint64 const sincePenUp = job_.elapsed.elapsed() - job_.penUpAt;
        if (sincePenUp < job_.wallGapMs)
            return false;
        int const idle = engineIdle(notebook);
        if (job_.waitIdle && idle == 0) {
            if (sincePenUp < job_.wallGapMs + job_.idleTimeoutMs)
                return false;
            ++job_.idleTimeouts;
        }
        if (job_.waitIdle && job_.sentStrokes > 0)
            job_.idleWaitMs += qMax<qint64>(0, sincePenUp - job_.wallGapMs);
        if (idle == 0)
            ++job_.busyAtPenDown;
        // The count is read here, with the pen up and after the wait, so it
        // is the notebook's state as the previous stroke left it.
        if (job_.countStrokes && job_.counts.size() < job_.sentStrokes)
            job_.counts.append(inkStrokes(notebook));
        return true;
    }

    // All strokes are sent. Give the engine a moment to finish before the
    // reply, so the final count and status describe the finished page.
    void settle() {
        job_.settling = true;
        QString reason;
        QWidget* const notebook = openNotebook(&reason);
        qint64 const sincePenUp = job_.elapsed.elapsed() - job_.penUpAt;
        if (notebook && engineIdle(notebook) == 0
                && sincePenUp < job_.idleTimeoutMs) {
            return;
        }
        if (job_.countStrokes && notebook) {
            while (job_.counts.size() < job_.sentStrokes)
                job_.counts.append(inkStrokes(notebook));
        }
        finish(true, "", QString());
    }

    void tick() {
        if (!job_.active) {
            timer_->stop();
            return;
        }
        try {
            advance();
        } catch (...) {
            finish(false, "exception", QString());
        }
    }

    void advance() {
        if (job_.cancelRequested) {
            finish(false, "interrupted", job_.cancelReason);
            return;
        }
        if (job_.settling || (!job_.down && job_.stroke >= job_.strokes.size())) {
            settle();
            return;
        }
        QString reason;
        QWidget* const notebook = usableNotebook(&reason);
        if (!notebook) {
            finish(false, "not-usable", reason);
            return;
        }
        if (!job_.down && !readyForPenDown(notebook))
            return;
        QRect const page = pageRect(notebook);
        for (int budget = job_.batch; budget > 0; --budget) {
            if (job_.stroke >= job_.strokes.size()) {
                settle();
                return;
            }
            Stroke const& stroke = job_.strokes.at(job_.stroke);
            if (!job_.down) {
                QString detail;
                if (!toolGuard(notebook, job_.expectedTool, &detail)) {
                    finish(false, "tool-guard", detail);
                    return;
                }
                QPoint const first = stroke.points.at(0);
                if (!page.contains(first)) {
                    finish(false, "page-moved", QString());
                    return;
                }
                job_.timestamp += static_cast<quint32>(job_.strokeGapMs);
                job_.last = first;
                job_.down = true;
                if (!sendPen(notebook, QEvent::TouchBegin, first)) {
                    job_.down = false;
                    finish(false, "no-touch-device", QString());
                    return;
                }
                job_.point = 1;
                ++job_.sentPoints;
                // Stock code may have re-selected a tool inside the begin
                // handler. Never continue a stroke with the wrong tool.
                if (api_.notePadActiveTool(notebook) != job_.expectedTool) {
                    finish(false, "tool-changed-at-begin", QString());
                    return;
                }
            } else if (job_.point < stroke.points.size()) {
                QPoint const next = stroke.points.at(job_.point);
                if (!page.contains(next)) {
                    finish(false, "page-moved", QString());
                    return;
                }
                job_.timestamp += static_cast<quint32>(job_.pointIntervalMs);
                job_.last = next;
                sendPen(notebook, QEvent::TouchUpdate, next);
                ++job_.point;
                ++job_.sentPoints;
            }
            if (job_.down && job_.point >= stroke.points.size()) {
                closeOpenStroke();
                ++job_.sentStrokes;
                ++job_.stroke;
                job_.point = 0;
                job_.penUpAt = job_.elapsed.elapsed();
                // A lasso stroke can open the selection menu as it ends, so
                // completion is decided before the next usability check.
                if (job_.stroke >= job_.strokes.size()) {
                    settle();
                    return;
                }
                // One stroke per tick at most: lets the engine and the
                // e-ink update settle between strokes.
                break;
            }
            if (job_.cancelRequested)
                break;
        }
    }

    FirmwareApi& api_;
    notebook_gestures::RuntimeState& notebooks_;
    Services services_;
    agent_selection::Engine selection_;
    agent_content::Engine content_;
    QElapsedTimer saveClock_;
    qint64 lastSaveMs_ = -1;
    PageInk pageInk_;
    InkStrokeCount inkStrokeCount_;
    EngineErrorDestructor engineErrorDestructor_;
    EditorIsIdle editorIsIdle_;
    SwipePage swipePage_;
    ScrollQuery scrollValue_;
    ScrollQuery scrollMaximum_;
    QFileSystemWatcher* watcher_;
    QTimer* timer_;
    ThemeSetInt themeSetTool_;
    ThemeSetInt themeSetSizeIndex_;
    ThemeSetInt themeSetColorIndex_;
    void* stylusManager_;
    StylusManagerTool stylusManagerTool_;
    Job job_;
    bool sending_;
    bool filterInstalled_;
    quint32 clock_;
};

} // namespace

void start(
        FirmwareApi& api,
        notebook_gestures::RuntimeState& notebooks,
        RuntimeState& state,
        void* iinknoteHandle,
        Services const& services) {
    if (state.bridge)
        return;
    try {
        QCoreApplication* const application = QCoreApplication::instance();
        if (!application || !iinknoteHandle)
            return;
        Bridge* const bridge = new Bridge(api, notebooks, services, application);
        if (!bridge->initialize(iinknoteHandle)) {
            delete bridge;
            trace("agent-bridge: unavailable (request directory)");
            return;
        }
        state.bridge = bridge;
        trace("agent-bridge: ready at /tmp/knp-agent protocol=5");
    } catch (...) {
        trace("agent-bridge: start threw; bridge unavailable");
    }
}

} // namespace agent_bridge
} // namespace cnt
