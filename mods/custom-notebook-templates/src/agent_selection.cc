#include "agent_selection.h"

#include "abi_types.h"
#include "firmware_api.h"
#include "firmware_resolver.h"
#include "notebook_widget.h"
#include "settings.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonValue>
#include <QVector>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace cnt {
namespace agent_selection {
namespace {

// Pinned libiink.so symbols (byte-identical on firmware 4.38.23697 & 4.38.23852).
struct SelectionPins {
    char const* selectionCtorSymbol;
    uintptr_t selectionCtorVma;
    char const* selectionSelectRectangleSymbol;
    uintptr_t selectionSelectRectangleVma;
    char const* selectionSelectCircleSymbol;
    uintptr_t selectionSelectCircleVma;
    char const* selectionSelectAllSymbol;
    uintptr_t selectionSelectAllVma;
    char const* selectionInkItemsCountSymbol;
    uintptr_t selectionInkItemsCountVma;
    char const* selectionExtentSymbol;
    uintptr_t selectionExtentVma;
    char const* selectionTransformSymbol;
    uintptr_t selectionTransformVma;
    char const* pagePasteSymbol;
    uintptr_t pagePasteVma;
    char const* transactionCtorSymbol;
    uintptr_t transactionCtorVma;
    char const* transactionCommitSymbol;
    uintptr_t transactionCommitVma;
    char const* transactionDtorSymbol;
    uintptr_t transactionDtorVma;
    char const* contentSelectionCtorSymbol;
    uintptr_t contentSelectionCtorVma;
    char const* contentSelectionDtorSymbol;
    uintptr_t contentSelectionDtorVma;
    char const* contentSelectionAddSelectionSymbol;
    uintptr_t contentSelectionAddSelectionVma;
    char const* contentSelectionGetBoxSymbol;
    uintptr_t contentSelectionGetBoxVma;
    char const* editorGetSelectionSymbol;
    uintptr_t editorGetSelectionVma;
    char const* editorSetSelectionSymbol;
    uintptr_t editorSetSelectionVma;
    char const* editorTransformSymbol;
    uintptr_t editorTransformVma;
    char const* editorEraseSymbol;
    uintptr_t editorEraseVma;
    char const* editorCopySymbol;
    uintptr_t editorCopyVma;
    char const* editorPasteSymbol;
    uintptr_t editorPasteVma;
    char const* editorApplyStyleSymbol;
    uintptr_t editorApplyStyleVma;
    char const* editorConvertSymbol;
    uintptr_t editorConvertVma;
};

SelectionPins const kPins = {
    "_ZN3atk4core9SelectionC1ERKNS0_4PageE",
    0x9e5b60,
    "_ZN3atk4core9Selection15selectRectangleEPKNS0_9RectangleENS1_4ModeE",
    0x9e2884,
    "_ZN3atk4core9Selection12selectCircleEPK9_voCircleNS1_4ModeE",
    0x9e294c,
    "_ZN3atk4core9Selection9selectAllEv",
    0x9e1cdc,
    "_ZNK3atk4core9Selection13inkItemsCountEv",
    0x9e385c,
    "_ZNK3atk4core9Selection6extentENS1_12ExtentPolicyE",
    0x9e2f38,
    "_ZN3atk4core9Selection9transformERKNS0_9TransformE",
    0x9e3c40,
    "_ZN3atk4core4Page5pasteERKNS0_9SelectionE",
    0x9f9d58,
    "_ZN3atk4core11TransactionC1ERKNS0_4PageEtNS1_7TagModeE",
    0xab6708,
    "_ZN3atk4core11Transaction6commitEv",
    0xab6218,
    "_ZN3atk4core11TransactionD1Ev",
    0xab5dc0,
    "_ZN8myscript4iink20ContentSelectionImplC1ESt10shared_ptrINS0_11ContentPartEE",
    0x3fdb2c,
    "_ZN8myscript4iink20ContentSelectionImplD1Ev",
    0x3fdce4,
    "_ZN8myscript4iink20ContentSelectionImpl12addSelectionERKN3atk4core9SelectionE",
    0x3fd064,
    "_ZN8myscript4iink20ContentSelectionImpl6getBoxEv",
    0x3fd428,
    "_ZN8myscript4iink10EditorImpl12getSelectionEv",
    0x434e5c,
    "_ZN8myscript4iink10EditorImpl12setSelectionESt10shared_ptrINS0_16ContentSelectionEE",
    0x43529c,
    "_ZN8myscript4iink10EditorImpl9transformESt10shared_ptrINS0_16ContentSelectionEERKNS0_8graphics9TransformE",
    0x435700,
    "_ZN8myscript4iink10EditorImpl5eraseESt10shared_ptrINS0_16ContentSelectionEE",
    0x435ae8,
    "_ZN8myscript4iink10EditorImpl4copyESt10shared_ptrINS0_16ContentSelectionEE",
    0x4329d0,
    "_ZN8myscript4iink10EditorImpl5pasteEff",
    0x43357c,
    "_ZN8myscript4iink10EditorImpl10applyStyleESt10shared_ptrINS0_16ContentSelectionEERKNS0_6StringE",
    0x4363b0,
    "_ZN8myscript4iink10EditorImpl7convertESt10shared_ptrINS0_16ContentSelectionEENS0_15ConversionStateE",
    0x4317ec
};

enum SelectionConstants {
    kSelectionModeReplace = 0,
    kSelectionModeIntersect = 2,
    kExtentPolicyInk = 1,
    kConversionStateHandwriting = 1,
    kConversionStateDigitalPublish = 2,
    kConversionStateDigitalEdit = 4,
    kMaximumPolygonVertices = 4096
};

double roundTenth(double value) {
    double const scaled = value * 10.0;
    int const rounded = static_cast<int>(
        scaled >= 0.0 ? scaled + 0.5 : scaled - 0.5);
    return static_cast<double>(rounded) / 10.0;
}

// Range-reduced Taylor sin/cos in degrees (full double precision, no libm
// sincos import so loader binary parity stays unchanged).
void sincosDegrees(double degrees, double* outSin, double* outCos) {
    double const pi = 3.14159265358979323846;
    double const twoPi = 2.0 * pi;
    double const halfPi = 0.5 * pi;
    double rad = degrees * (pi / 180.0);
    int const turns = static_cast<int>(
        rad >= 0.0 ? (rad / twoPi + 0.5) : (rad / twoPi - 0.5));
    rad -= static_cast<double>(turns) * twoPi;
    double signCos = 1.0;
    if (rad > halfPi) {
        rad = pi - rad;
        signCos = -1.0;
    } else if (rad < -halfPi) {
        rad = -pi - rad;
        signCos = -1.0;
    }
    double const x2 = rad * rad;
    double sTerm = rad;
    double sSum = rad;
    double cTerm = 1.0;
    double cSum = 1.0;
    for (int k = 1; k <= 10; ++k) {
        sTerm *= -x2 / static_cast<double>((2 * k) * (2 * k + 1));
        sSum += sTerm;
        cTerm *= -x2 / static_cast<double>((2 * k - 1) * (2 * k));
        cSum += cTerm;
    }
    *outSin = sSum;
    *outCos = signCos * cSum;
}

struct ContentSelectionOpaque;
typedef std::shared_ptr<ContentSelectionOpaque> SharedContentSelection;

// atk::core::Rectangle: {x, y, width, height} (verified via Rectangle::fromExtent
// at libiink ELF 0xaae8f8).
struct SelectionRectangle {
    float x;
    float y;
    float width;
    float height;
};
static_assert(sizeof(SelectionRectangle) == 16, "unexpected Rectangle ABI");

// _voCircle / myscript::ink::Circle: {x, y, radius}.
struct SelectionCircle {
    float x;
    float y;
    float radius;
};
static_assert(sizeof(SelectionCircle) == 12, "unexpected Circle ABI");

// myscript::iink::graphics::Rectangle returned in s0..s3 by ContentSelectionImpl::getBox
// (verified at libiink ELF 0x3fd826..0x3fd842).
struct SelectionBox {
    float x;
    float y;
    float width;
    float height;
};
static_assert(sizeof(SelectionBox) == 16, "unexpected Box ABI");

// atk::core::Transform: 6 row-major floats {xx, xy, tx, yx, yy, ty}
// (verified via Transform::Transform at libiink ELF 0xab73ec..0xab7400).
struct AtkTransform {
    float xx;
    float xy;
    float tx;
    float yx;
    float yy;
    float ty;
};
static_assert(sizeof(AtkTransform) == 24, "unexpected atk::core::Transform ABI");

// ContentSelectionImpl is 0x38 bytes (verified via constructor ELF 0x3fdb2c and
// EditorImpl::getSelection inplace allocation of 0x44 = 0xc + 0x38).
struct ContentSelectionStorage {
    alignas(8) unsigned char bytes[64];
};

typedef void (*SelectionCtorFn)(void* selection, void const* page);
typedef void* (*SelectionSelectRectangleFn)(
    void* selection, SelectionRectangle const* rect, int mode);
typedef void* (*SelectionSelectCircleFn)(
    void* selection, SelectionCircle const* circle, int mode);
typedef void* (*SelectionSelectAllFn)(void* selection);
typedef int (*SelectionInkItemsCountFn)(void const* selection);
typedef ExtentOpaque (*SelectionExtentFn)(void const* selection, int policy);
typedef void (*SelectionTransformFn)(
    void* selection, AtkTransform const& transform);
typedef void (*PagePasteFn)(
    void* resultSelection, void* page, void const* sourceSelection);
typedef void (*TransactionCtorFn)(
    void* tx, void const* page, uint16_t tag, int tagMode);
typedef void (*TransactionCommitFn)(void* tx);
typedef void (*TransactionDtorFn)(void* tx);
typedef void (*ContentSelectionCtorFn)(void* self, SharedPart part);
typedef void (*ContentSelectionDtorFn)(void* self);
typedef void (*ContentSelectionAddSelectionFn)(
    void* self, void const* selection);
typedef SelectionBox (*ContentSelectionGetBoxFn)(void* self);
typedef SharedContentSelection (*EditorGetSelectionFn)(void* editor);
typedef void (*EditorSetSelectionFn)(
    void* editor, SharedContentSelection selection);
typedef void (*EditorTransformFn)(
    void* editor,
    SharedContentSelection selection,
    RendererViewTransformOpaque const& transform);
typedef void (*EditorEraseFn)(void* editor, SharedContentSelection selection);
typedef void (*EditorCopyFn)(void* editor, SharedContentSelection selection);
typedef void (*EditorPasteFn)(void* editor, float x, float y);
typedef void (*EditorApplyStyleFn)(
    void* editor,
    SharedContentSelection selection,
    IInkStringStorage const& style);
typedef void (*EditorConvertFn)(
    void* editor,
    SharedContentSelection selection,
    int conversionState);

struct Affine2D {
    double xx;
    double xy;
    double x0;
    double yx;
    double yy;
    double y0;

    static Affine2D identity() {
        Affine2D const m = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0};
        return m;
    }

    static Affine2D fromViewTransform(RendererViewTransformOpaque const& t) {
        Affine2D const m = {t.xx, t.xy, t.x0, t.yx, t.yy, t.y0};
        return m;
    }

    RendererViewTransformOpaque toGraphicsTransform() const {
        RendererViewTransformOpaque const t = {xx, xy, x0, yx, yy, y0};
        return t;
    }

    AtkTransform toAtkTransform() const {
        AtkTransform const t = {
            static_cast<float>(xx),
            static_cast<float>(xy),
            static_cast<float>(x0),
            static_cast<float>(yx),
            static_cast<float>(yy),
            static_cast<float>(y0)
        };
        return t;
    }

    double det() const {
        return xx * yy - xy * yx;
    }

    bool invert(Affine2D* out) const {
        double const d = det();
        if (std::fabs(d) < 1e-12)
            return false;
        out->xx = yy / d;
        out->xy = -xy / d;
        out->yx = -yx / d;
        out->yy = xx / d;
        out->x0 = -(out->xx * x0 + out->xy * y0);
        out->y0 = -(out->yx * x0 + out->yy * y0);
        return true;
    }

    void map(double x, double y, double* ox, double* oy) const {
        *ox = xx * x + xy * y + x0;
        *oy = yx * x + yy * y + y0;
    }

    static Affine2D multiply(Affine2D const& a, Affine2D const& b) {
        Affine2D r;
        r.xx = a.xx * b.xx + a.xy * b.yx;
        r.xy = a.xx * b.xy + a.xy * b.yy;
        r.x0 = a.xx * b.x0 + a.xy * b.y0 + a.x0;
        r.yx = a.yx * b.xx + a.yy * b.yx;
        r.yy = a.yx * b.xy + a.yy * b.yy;
        r.y0 = a.yx * b.x0 + a.yy * b.y0 + a.y0;
        return r;
    }
};

struct RectD {
    double x;
    double y;
    double w;
    double h;
    bool valid;

    RectD() : x(0.0), y(0.0), w(0.0), h(0.0), valid(false) {}
    RectD(double x_, double y_, double w_, double h_)
        : x(x_), y(y_), w(w_), h(h_), valid(true) {}
};

QJsonObject rectJson(RectD const& r) {
    QJsonObject o;
    o.insert(QLatin1String("x"), roundTenth(r.x));
    o.insert(QLatin1String("y"), roundTenth(r.y));
    o.insert(QLatin1String("width"), roundTenth(r.w));
    o.insert(QLatin1String("height"), roundTenth(r.h));
    return o;
}

RectD mapModelExtentToScreen(
        ExtentOpaque const& ext,
        Affine2D const& viewFromModel,
        QPoint const& pageOrigin) {
    double const xs[2] = {ext.left, ext.right};
    double const ys[2] = {ext.top, ext.bottom};
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;
    bool first = true;
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 2; ++j) {
            double vx = 0.0;
            double vy = 0.0;
            viewFromModel.map(xs[i], ys[j], &vx, &vy);
            vx += pageOrigin.x();
            vy += pageOrigin.y();
            if (first) {
                minX = maxX = vx;
                minY = maxY = vy;
                first = false;
            } else {
                minX = std::min(minX, vx);
                minY = std::min(minY, vy);
                maxX = std::max(maxX, vx);
                maxY = std::max(maxY, vy);
            }
        }
    }
    return RectD(minX, minY, std::max(0.0, maxX - minX), std::max(0.0, maxY - minY));
}

RectD mapModelBoxToScreen(
        SelectionBox const& box,
        Affine2D const& viewFromModel,
        QPoint const& pageOrigin) {
    ExtentOpaque const ext = {
        box.x, box.y, box.x + box.width, box.y + box.height
    };
    return mapModelExtentToScreen(ext, viewFromModel, pageOrigin);
}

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

// atk::core::Selection is a single std::shared_ptr<SelectionPrivate> (8 bytes).
struct CoreSelectionBox {
    union Storage {
        std::shared_ptr<void> priv;
        unsigned char raw[sizeof(std::shared_ptr<void>)];

        Storage() {}
        ~Storage() {}
    } storage;
    bool constructed;

    CoreSelectionBox() : constructed(false) {
        std::memset(storage.raw, 0, sizeof(storage.raw));
    }

    ~CoreSelectionBox() {
        if (constructed) {
            typedef std::shared_ptr<void> SharedVoid;
            storage.priv.~SharedVoid();
        }
    }

    void* ptr() { return storage.raw; }
    void const* ptr() const { return storage.raw; }
};

struct TransactionBox {
    alignas(8) unsigned char bytes[64];
    TransactionDtorFn dtor;
    bool constructed;

    explicit TransactionBox(TransactionDtorFn dtor_)
        : dtor(dtor_), constructed(false) {
        std::memset(bytes, 0, sizeof(bytes));
    }

    ~TransactionBox() {
        if (constructed && dtor)
            dtor(bytes);
    }
};

struct ScopedIInkString {
    IInkStringStorage value;

    ScopedIInkString(FirmwareApi& api, char const* utf8) {
        value.impl = nullptr;
        api.iinkStringCtor(&value, utf8);
    }

    ~ScopedIInkString() {
        delete value.impl;
    }
};

struct ContentSelectionDeleter {
    ContentSelectionDtorFn dtor;

    void operator()(ContentSelectionOpaque* ptr) const {
        if (!ptr)
            return;
        if (dtor)
            dtor(ptr);
        delete reinterpret_cast<ContentSelectionStorage*>(ptr);
    }
};

bool parseFiniteDouble(QJsonValue const& v, double* out) {
    if (!v.isDouble())
        return false;
    double const d = v.toDouble();
    if (!std::isfinite(d))
        return false;
    *out = d;
    return true;
}

bool parsePointArray(QJsonArray const& arr, double* x, double* y) {
    return arr.size() == 2
        && parseFiniteDouble(arr.at(0), x)
        && parseFiniteDouble(arr.at(1), y);
}

bool parseRectArray(QJsonArray const& arr, RectD* out) {
    if (arr.size() != 4)
        return false;
    double x = 0.0;
    double y = 0.0;
    double w = 0.0;
    double h = 0.0;
    if (!parseFiniteDouble(arr.at(0), &x)
            || !parseFiniteDouble(arr.at(1), &y)
            || !parseFiniteDouble(arr.at(2), &w)
            || !parseFiniteDouble(arr.at(3), &h)
            || w <= 0.0 || h <= 0.0) {
        return false;
    }
    *out = RectD(x, y, w, h);
    return true;
}

void refreshNotebook(FirmwareApi& api, QWidget* notebook) {
    if (api.widgetRefresh) {
        try {
            api.widgetRefresh(notebook);
        } catch (...) {
        }
    }
    if (notebook)
        notebook->update();
}

} // namespace

struct Engine::Impl {
    SelectionCtorFn selectionCtor;
    SelectionSelectRectangleFn selectionSelectRectangle;
    SelectionSelectCircleFn selectionSelectCircle;
    SelectionSelectAllFn selectionSelectAll;
    SelectionInkItemsCountFn selectionInkItemsCount;
    SelectionExtentFn selectionExtent;
    SelectionTransformFn selectionTransform;
    PagePasteFn pagePaste;
    TransactionCtorFn transactionCtor;
    TransactionCommitFn transactionCommit;
    TransactionDtorFn transactionDtor;
    ContentSelectionCtorFn contentSelectionCtor;
    ContentSelectionDtorFn contentSelectionDtor;
    ContentSelectionAddSelectionFn contentSelectionAddSelection;
    ContentSelectionGetBoxFn contentSelectionGetBox;
    EditorGetSelectionFn editorGetSelection;
    EditorSetSelectionFn editorSetSelection;
    EditorTransformFn editorTransform;
    EditorEraseFn editorErase;
    EditorCopyFn editorCopy;
    EditorPasteFn editorPaste;
    EditorApplyStyleFn editorApplyStyle;
    EditorConvertFn editorConvert;
    bool coreReady;

    Impl()
        : selectionCtor(nullptr),
          selectionSelectRectangle(nullptr),
          selectionSelectCircle(nullptr),
          selectionSelectAll(nullptr),
          selectionInkItemsCount(nullptr),
          selectionExtent(nullptr),
          selectionTransform(nullptr),
          pagePaste(nullptr),
          transactionCtor(nullptr),
          transactionCommit(nullptr),
          transactionDtor(nullptr),
          contentSelectionCtor(nullptr),
          contentSelectionDtor(nullptr),
          contentSelectionAddSelection(nullptr),
          contentSelectionGetBox(nullptr),
          editorGetSelection(nullptr),
          editorSetSelection(nullptr),
          editorTransform(nullptr),
          editorErase(nullptr),
          editorCopy(nullptr),
          editorPaste(nullptr),
          editorApplyStyle(nullptr),
          editorConvert(nullptr),
          coreReady(false) {}

    SharedContentSelection wrapSelection(
            SharedPart const& part,
            CoreSelectionBox const& sel) const {
        ContentSelectionStorage* const storage = new ContentSelectionStorage();
        std::memset(storage, 0, sizeof(*storage));
        try {
            contentSelectionCtor(storage, part);
        } catch (...) {
            delete storage;
            throw;
        }
        ContentSelectionDeleter const deleter = {contentSelectionDtor};
        SharedContentSelection wrapped(
            reinterpret_cast<ContentSelectionOpaque*>(storage), deleter);
        contentSelectionAddSelection(wrapped.get(), sel.ptr());
        return wrapped;
    }

    bool computeViewTransform(
            QJsonObject const& request,
            RectD const& box,
            QPoint const& pageOrigin,
            bool isMove,
            Affine2D* outViewTransform,
            QString* errorCode,
            QString* errorDetail) const {
        if (!box.valid) {
            *errorCode = QLatin1String("empty-selection");
            return false;
        }
        double dx = 0.0;
        double dy = 0.0;
        double sx = 1.0;
        double sy = 1.0;
        double rotateDeg = 0.0;
        double ax = box.x + box.w * 0.5;
        double ay = box.y + box.h * 0.5;

        if (isMove) {
            bool const hasTo = request.contains(QLatin1String("to"));
            bool const hasCenterTo = request.contains(QLatin1String("center_to"));
            bool const hasDx = request.contains(QLatin1String("dx"));
            bool const hasDy = request.contains(QLatin1String("dy"));
            if (hasTo) {
                double tx = 0.0;
                double ty = 0.0;
                if (!parsePointArray(request.value(QLatin1String("to")).toArray(), &tx, &ty)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("to must be [x, y]");
                    return false;
                }
                dx = tx - box.x;
                dy = ty - box.y;
            } else if (hasCenterTo) {
                double cx = 0.0;
                double cy = 0.0;
                if (!parsePointArray(request.value(QLatin1String("center_to")).toArray(), &cx, &cy)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("center_to must be [x, y]");
                    return false;
                }
                dx = cx - (box.x + box.w * 0.5);
                dy = cy - (box.y + box.h * 0.5);
            } else if (hasDx || hasDy) {
                if (hasDx && !parseFiniteDouble(request.value(QLatin1String("dx")), &dx)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("dx must be a number");
                    return false;
                }
                if (hasDy && !parseFiniteDouble(request.value(QLatin1String("dy")), &dy)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("dy must be a number");
                    return false;
                }
            } else {
                *errorCode = QLatin1String("bad-transform");
                *errorDetail = QLatin1String("move requires dx/dy, to, or center_to");
                return false;
            }
        } else if (request.contains(QLatin1String("to_box"))) {
            RectD target;
            if (!parseRectArray(request.value(QLatin1String("to_box")).toArray(), &target)) {
                *errorCode = QLatin1String("bad-transform");
                *errorDetail = QLatin1String("to_box must be [x, y, w, h] with w,h > 0");
                return false;
            }
            if (box.w < 1e-3 || box.h < 1e-3) {
                *errorCode = QLatin1String("bad-transform");
                *errorDetail = QLatin1String("selection has zero width or height");
                return false;
            }
            bool const keepAspect =
                request.value(QLatin1String("keep_aspect")).toBool(true);
            if (keepAspect) {
                double const s = std::min(target.w / box.w, target.h / box.h);
                sx = s;
                sy = s;
                ax = box.x + box.w * 0.5;
                ay = box.y + box.h * 0.5;
                dx = (target.x + target.w * 0.5) - ax;
                dy = (target.y + target.h * 0.5) - ay;
            } else {
                sx = target.w / box.w;
                sy = target.h / box.h;
                ax = box.x;
                ay = box.y;
                dx = target.x - box.x;
                dy = target.y - box.y;
            }
        } else {
            if (request.contains(QLatin1String("scale"))) {
                double s = 1.0;
                if (!parseFiniteDouble(request.value(QLatin1String("scale")), &s)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("scale must be a number");
                    return false;
                }
                sx = s;
                sy = s;
            }
            if (request.contains(QLatin1String("sx"))) {
                if (!parseFiniteDouble(request.value(QLatin1String("sx")), &sx)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("sx must be a number");
                    return false;
                }
            }
            if (request.contains(QLatin1String("sy"))) {
                if (!parseFiniteDouble(request.value(QLatin1String("sy")), &sy)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("sy must be a number");
                    return false;
                }
            }
            if (request.contains(QLatin1String("rotate"))) {
                if (!parseFiniteDouble(request.value(QLatin1String("rotate")), &rotateDeg)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("rotate must be degrees");
                    return false;
                }
            }
            if (request.contains(QLatin1String("to"))) {
                double tx = 0.0;
                double ty = 0.0;
                if (!parsePointArray(request.value(QLatin1String("to")).toArray(), &tx, &ty)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("to must be [x, y]");
                    return false;
                }
                dx = tx - box.x;
                dy = ty - box.y;
            } else if (request.contains(QLatin1String("center_to"))) {
                double cx = 0.0;
                double cy = 0.0;
                if (!parsePointArray(request.value(QLatin1String("center_to")).toArray(), &cx, &cy)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("center_to must be [x, y]");
                    return false;
                }
                dx = cx - (box.x + box.w * 0.5);
                dy = cy - (box.y + box.h * 0.5);
            } else {
                if (request.contains(QLatin1String("dx"))
                        && !parseFiniteDouble(request.value(QLatin1String("dx")), &dx)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("dx must be a number");
                    return false;
                }
                if (request.contains(QLatin1String("dy"))
                        && !parseFiniteDouble(request.value(QLatin1String("dy")), &dy)) {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("dy must be a number");
                    return false;
                }
            }
            if (request.contains(QLatin1String("anchor"))) {
                QJsonValue const anchor = request.value(QLatin1String("anchor"));
                if (anchor.isArray()) {
                    if (!parsePointArray(anchor.toArray(), &ax, &ay)) {
                        *errorCode = QLatin1String("bad-transform");
                        *errorDetail = QLatin1String("anchor array must be [x, y]");
                        return false;
                    }
                } else if (anchor.isString()) {
                    QString const name = anchor.toString();
                    if (name == QLatin1String("center")) {
                        ax = box.x + box.w * 0.5;
                        ay = box.y + box.h * 0.5;
                    } else if (name == QLatin1String("top-left")) {
                        ax = box.x;
                        ay = box.y;
                    } else if (name == QLatin1String("top-right")) {
                        ax = box.x + box.w;
                        ay = box.y;
                    } else if (name == QLatin1String("bottom-left")) {
                        ax = box.x;
                        ay = box.y + box.h;
                    } else if (name == QLatin1String("bottom-right")) {
                        ax = box.x + box.w;
                        ay = box.y + box.h;
                    } else {
                        *errorCode = QLatin1String("bad-transform");
                        *errorDetail = QLatin1String("unknown anchor");
                        return false;
                    }
                } else {
                    *errorCode = QLatin1String("bad-transform");
                    *errorDetail = QLatin1String("invalid anchor");
                    return false;
                }
            }
        }

        if (sx < 0.02 || sx > 50.0 || sy < 0.02 || sy > 50.0) {
            *errorCode = QLatin1String("bad-transform");
            *errorDetail = QLatin1String("scale must be in [0.02, 50.0]");
            return false;
        }
        if (std::fabs(dx) > 20000.0 || std::fabs(dy) > 20000.0) {
            *errorCode = QLatin1String("bad-transform");
            *errorDetail = QLatin1String("translation out of range");
            return false;
        }

        // Convert anchor from screen coordinates to editor-local view coordinates.
        double const lax = ax - pageOrigin.x();
        double const lay = ay - pageOrigin.y();
        double s = 0.0;
        double c = 1.0;
        sincosDegrees(rotateDeg, &s, &c);

        // M_view = T(dx, dy) * T(lax, lay) * R(rad) * S(sx, sy) * T(-lax, -lay)
        Affine2D const tNeg = {1.0, 0.0, -lax, 0.0, 1.0, -lay};
        Affine2D const rs = {c * sx, -s * sy, 0.0, s * sx, c * sy, 0.0};
        Affine2D const tPos = {1.0, 0.0, lax + dx, 0.0, 1.0, lay + dy};
        *outViewTransform = Affine2D::multiply(tPos, Affine2D::multiply(rs, tNeg));
        return true;
    }

    bool buildTargetSelection(
            FirmwareApi& api,
            agent_bridge::Services const& services,
            QWidget* notebook,
            void* editor,
            SharedPart const& part,
            PageBox const& page,
            Affine2D const& viewFromModel,
            Affine2D const& modelFromView,
            QPoint const& pageOrigin,
            QJsonObject const& request,
            CoreSelectionBox* coreSel,
            SharedContentSelection* contentSel,
            bool* usedCurrent,
            bool* empty,
            int* strokeCount,
            RectD* screenBox,
            QString* errorCode,
            QString* errorDetail) const {
        *usedCurrent = false;
        *empty = true;
        *strokeCount = -1;
        *screenBox = RectD();

        bool const hasCurrent = request.value(QLatin1String("current")).toBool(false);
        bool const hasBox = request.contains(QLatin1String("box"));
        bool const hasPolygon = request.contains(QLatin1String("polygon"));
        bool const hasCircle = request.contains(QLatin1String("circle"));
        bool const hasAll = request.value(QLatin1String("all")).toBool(false);
        bool const hasLayer = request.contains(QLatin1String("layer"));

        int const geomCount =
            (hasBox ? 1 : 0) + (hasPolygon ? 1 : 0)
            + (hasCircle ? 1 : 0) + (hasAll ? 1 : 0);

        if (hasCurrent) {
            if (geomCount > 0 || hasLayer) {
                *errorCode = QLatin1String("bad-selector");
                *errorDetail = QLatin1String("current cannot be combined with geometry or layer");
                return false;
            }
            *usedCurrent = true;
            *contentSel = editorGetSelection(editor);
            if (!*contentSel) {
                *empty = true;
                *strokeCount = 0;
                return true;
            }
            SelectionBox const mbox = contentSelectionGetBox(contentSel->get());
            if (mbox.width <= 0.0f && mbox.height <= 0.0f) {
                *empty = true;
                *strokeCount = 0;
                return true;
            }
            *empty = false;
            *screenBox = mapModelBoxToScreen(mbox, viewFromModel, pageOrigin);
            return true;
        }

        if (geomCount > 1) {
            *errorCode = QLatin1String("bad-selector");
            *errorDetail = QLatin1String("give at most one of box, polygon, circle, or all");
            return false;
        }
        if (geomCount == 0 && !hasLayer) {
            *errorCode = QLatin1String("bad-selector");
            *errorDetail = QLatin1String("specify box, polygon, circle, layer, all, or current");
            return false;
        }

        // Resolve optional layer number to MyScript layer id before touching Selection.
        std::string layerId;
        if (hasLayer) {
            if (!services.listLayers) {
                *errorCode = QLatin1String("unavailable");
                *errorDetail = QLatin1String("layers");
                return false;
            }
            QVector<agent_bridge::Layer> layers;
            QString activeId;
            QString layerError;
            if (!services.listLayers(notebook, &layers, &activeId, &layerError)) {
                *errorCode = QLatin1String("layer-failed");
                *errorDetail = layerError;
                return false;
            }
            int const number = request.value(QLatin1String("layer")).toInt(0);
            if (number < 1 || number > layers.size()) {
                *errorCode = QLatin1String("no-such-layer");
                *errorDetail = QString::number(number)
                    + QLatin1String(" of ") + QString::number(layers.size());
                return false;
            }
            QByteArray const utf8 = layers.at(number - 1).id.toUtf8();
            layerId = std::string(utf8.constData());
        }

        selectionCtor(coreSel->ptr(), page.bytes);
        coreSel->constructed = true;

        bool const hasGeometry = hasBox || hasPolygon || hasCircle;
        if (hasAll) {
            selectionSelectAll(coreSel->ptr());
        } else if (hasBox) {
            RectD box;
            if (!parseRectArray(request.value(QLatin1String("box")).toArray(), &box)) {
                *errorCode = QLatin1String("bad-selector");
                *errorDetail = QLatin1String("box must be [x, y, w, h] with w,h > 0");
                return false;
            }
            double const x0 = box.x - pageOrigin.x();
            double const y0 = box.y - pageOrigin.y();
            double const x1 = x0 + box.w;
            double const y1 = y0 + box.h;
            bool const axisAligned =
                std::fabs(modelFromView.xy) < 1e-9
                && std::fabs(modelFromView.yx) < 1e-9;
            if (axisAligned) {
                double mx0 = 0.0;
                double my0 = 0.0;
                double mx1 = 0.0;
                double my1 = 0.0;
                modelFromView.map(x0, y0, &mx0, &my0);
                modelFromView.map(x1, y1, &mx1, &my1);
                double const left = std::min(mx0, mx1);
                double const top = std::min(my0, my1);
                double const right = std::max(mx0, mx1);
                double const bottom = std::max(my0, my1);
                SelectionRectangle const rect = {
                    static_cast<float>(left),
                    static_cast<float>(top),
                    static_cast<float>(right - left),
                    static_cast<float>(bottom - top)
                };
                selectionSelectRectangle(coreSel->ptr(), &rect, kSelectionModeReplace);
            } else {
                SelectionPointOpaque corners[4];
                double const cx[4] = {x0, x1, x1, x0};
                double const cy[4] = {y0, y0, y1, y1};
                for (int i = 0; i < 4; ++i) {
                    double mx = 0.0;
                    double my = 0.0;
                    modelFromView.map(cx[i], cy[i], &mx, &my);
                    corners[i].x = static_cast<float>(mx);
                    corners[i].y = static_cast<float>(my);
                }
                api.selectionSelectPolygon(
                    coreSel->ptr(), corners, 4, kSelectionModeReplace);
            }
        } else if (hasPolygon) {
            QJsonArray const arr = request.value(QLatin1String("polygon")).toArray();
            std::vector<SelectionPointOpaque> pts;
            if (!arr.isEmpty() && arr.at(0).isArray()) {
                if (arr.size() < 3 || arr.size() > kMaximumPolygonVertices) {
                    *errorCode = QLatin1String("bad-selector");
                    *errorDetail = QLatin1String("polygon needs 3..4096 vertices");
                    return false;
                }
                pts.reserve(static_cast<size_t>(arr.size()));
                for (int i = 0; i < arr.size(); ++i) {
                    double vx = 0.0;
                    double vy = 0.0;
                    if (!parsePointArray(arr.at(i).toArray(), &vx, &vy)) {
                        *errorCode = QLatin1String("bad-selector");
                        *errorDetail = QLatin1String("polygon vertex must be [x, y]");
                        return false;
                    }
                    double mx = 0.0;
                    double my = 0.0;
                    modelFromView.map(vx - pageOrigin.x(), vy - pageOrigin.y(), &mx, &my);
                    SelectionPointOpaque const pt = {
                        static_cast<float>(mx), static_cast<float>(my)
                    };
                    pts.push_back(pt);
                }
            } else {
                if (arr.size() < 6 || arr.size() % 2 != 0
                        || arr.size() / 2 > kMaximumPolygonVertices) {
                    *errorCode = QLatin1String("bad-selector");
                    *errorDetail = QLatin1String("flat polygon needs 3..4096 [x,y] pairs");
                    return false;
                }
                pts.reserve(static_cast<size_t>(arr.size() / 2));
                for (int i = 0; i < arr.size(); i += 2) {
                    double vx = 0.0;
                    double vy = 0.0;
                    if (!parseFiniteDouble(arr.at(i), &vx)
                            || !parseFiniteDouble(arr.at(i + 1), &vy)) {
                        *errorCode = QLatin1String("bad-selector");
                        *errorDetail = QLatin1String("polygon coordinate must be a number");
                        return false;
                    }
                    double mx = 0.0;
                    double my = 0.0;
                    modelFromView.map(vx - pageOrigin.x(), vy - pageOrigin.y(), &mx, &my);
                    SelectionPointOpaque const pt = {
                        static_cast<float>(mx), static_cast<float>(my)
                    };
                    pts.push_back(pt);
                }
            }
            api.selectionSelectPolygon(
                coreSel->ptr(), &pts[0], static_cast<int>(pts.size()),
                kSelectionModeReplace);
        } else if (hasCircle) {
            QJsonArray const arr = request.value(QLatin1String("circle")).toArray();
            double vx = 0.0;
            double vy = 0.0;
            double radiusPx = 0.0;
            if (arr.size() != 3
                    || !parseFiniteDouble(arr.at(0), &vx)
                    || !parseFiniteDouble(arr.at(1), &vy)
                    || !parseFiniteDouble(arr.at(2), &radiusPx)
                    || radiusPx <= 0.0) {
                *errorCode = QLatin1String("bad-selector");
                *errorDetail = QLatin1String("circle must be [cx, cy, radius] with radius > 0");
                return false;
            }
            double mx = 0.0;
            double my = 0.0;
            modelFromView.map(vx - pageOrigin.x(), vy - pageOrigin.y(), &mx, &my);
            double const scale = std::sqrt(std::fabs(modelFromView.det()));
            SelectionCircle const circle = {
                static_cast<float>(mx),
                static_cast<float>(my),
                static_cast<float>(radiusPx * scale)
            };
            selectionSelectCircle(coreSel->ptr(), &circle, kSelectionModeReplace);
        }

        if (hasLayer) {
            int const mode = (geomCount > 0)
                ? kSelectionModeIntersect
                : kSelectionModeReplace;
            api.selectionSelectLayer(coreSel->ptr(), layerId, mode);
        }

        if (hasGeometry && request.value(QLatin1String("adjust_strokes")).toBool(true)) {
            double threshold = 0.0;
            if (request.contains(QLatin1String("adjust_threshold"))) {
                if (!parseFiniteDouble(request.value(QLatin1String("adjust_threshold")), &threshold)
                        || threshold < 0.0 || threshold > 1.0) {
                    *errorCode = QLatin1String("bad-selector");
                    *errorDetail = QLatin1String("adjust_threshold must be in [0, 1]");
                    return false;
                }
            }
            api.selectionAdjustToStrokeBoundaries(
                coreSel->ptr(), static_cast<float>(threshold));
        }

        *empty = api.selectionIsEmpty(coreSel->ptr());
        *strokeCount = *empty ? 0 : selectionInkItemsCount(coreSel->ptr());
        if (!*empty) {
            ExtentOpaque const ext = selectionExtent(coreSel->ptr(), kExtentPolicyInk);
            *screenBox = mapModelExtentToScreen(ext, viewFromModel, pageOrigin);
            *contentSel = wrapSelection(part, *coreSel);
        }
        return true;
    }
};

Engine::Engine() : impl_(new Impl()) {}

Engine::~Engine() {
    delete impl_;
}

void Engine::resolve(FirmwareApi const& api, void* iinkHandle) {
    impl_->coreReady = false;
    if (!iinkHandle)
        return;

    bool const apiReady = api.editorGetPart && api.editorGetRenderer
        && api.rendererGetViewTransform && api.partGetPage && api.pageDestructor
        && api.selectionSelectPolygon && api.selectionSelectLayer
        && api.selectionSelectNone && api.selectionIsEmpty
        && api.selectionAdjustToStrokeBoundaries;
    if (!apiReady) {
        trace("agent-selection: FirmwareApi prerequisites missing");
        return;
    }

    if (!resolvePinned(iinkHandle, kPins.selectionCtorSymbol,
                kPins.selectionCtorVma, &impl_->selectionCtor)
            || !resolvePinned(iinkHandle, kPins.selectionSelectRectangleSymbol,
                kPins.selectionSelectRectangleVma,
                &impl_->selectionSelectRectangle)
            || !resolvePinned(iinkHandle, kPins.selectionSelectCircleSymbol,
                kPins.selectionSelectCircleVma, &impl_->selectionSelectCircle)
            || !resolvePinned(iinkHandle, kPins.selectionSelectAllSymbol,
                kPins.selectionSelectAllVma, &impl_->selectionSelectAll)
            || !resolvePinned(iinkHandle, kPins.selectionInkItemsCountSymbol,
                kPins.selectionInkItemsCountVma,
                &impl_->selectionInkItemsCount)
            || !resolvePinned(iinkHandle, kPins.selectionExtentSymbol,
                kPins.selectionExtentVma, &impl_->selectionExtent)
            || !resolvePinned(iinkHandle, kPins.contentSelectionCtorSymbol,
                kPins.contentSelectionCtorVma, &impl_->contentSelectionCtor)
            || !resolvePinned(iinkHandle, kPins.contentSelectionDtorSymbol,
                kPins.contentSelectionDtorVma, &impl_->contentSelectionDtor)
            || !resolvePinned(iinkHandle,
                kPins.contentSelectionAddSelectionSymbol,
                kPins.contentSelectionAddSelectionVma,
                &impl_->contentSelectionAddSelection)
            || !resolvePinned(iinkHandle, kPins.contentSelectionGetBoxSymbol,
                kPins.contentSelectionGetBoxVma,
                &impl_->contentSelectionGetBox)
            || !resolvePinned(iinkHandle, kPins.editorGetSelectionSymbol,
                kPins.editorGetSelectionVma, &impl_->editorGetSelection)
            || !resolvePinned(iinkHandle, kPins.editorSetSelectionSymbol,
                kPins.editorSetSelectionVma, &impl_->editorSetSelection)) {
        trace("agent-selection: core selection symbols unavailable");
        return;
    }

    impl_->coreReady = true;

    resolvePinned(iinkHandle, kPins.selectionTransformSymbol,
        kPins.selectionTransformVma, &impl_->selectionTransform);
    resolvePinned(iinkHandle, kPins.pagePasteSymbol,
        kPins.pagePasteVma, &impl_->pagePaste);
    if (!resolvePinned(iinkHandle, kPins.transactionCtorSymbol,
                kPins.transactionCtorVma, &impl_->transactionCtor)
            || !resolvePinned(iinkHandle, kPins.transactionCommitSymbol,
                kPins.transactionCommitVma, &impl_->transactionCommit)
            || !resolvePinned(iinkHandle, kPins.transactionDtorSymbol,
                kPins.transactionDtorVma, &impl_->transactionDtor)) {
        impl_->transactionCtor = nullptr;
        impl_->transactionCommit = nullptr;
        impl_->transactionDtor = nullptr;
    }
    resolvePinned(iinkHandle, kPins.editorTransformSymbol,
        kPins.editorTransformVma, &impl_->editorTransform);
    resolvePinned(iinkHandle, kPins.editorEraseSymbol,
        kPins.editorEraseVma, &impl_->editorErase);
    resolvePinned(iinkHandle, kPins.editorCopySymbol,
        kPins.editorCopyVma, &impl_->editorCopy);
    resolvePinned(iinkHandle, kPins.editorPasteSymbol,
        kPins.editorPasteVma, &impl_->editorPaste);
    if (api.iinkStringCtor) {
        resolvePinned(iinkHandle, kPins.editorApplyStyleSymbol,
            kPins.editorApplyStyleVma, &impl_->editorApplyStyle);
    }
    resolvePinned(iinkHandle, kPins.editorConvertSymbol,
        kPins.editorConvertVma, &impl_->editorConvert);

    trace("agent-selection: ready");
}

Capabilities Engine::capabilities() const {
    Capabilities cap;
    cap.selection = impl_->coreReady;
    cap.transform = impl_->coreReady && impl_->editorTransform != nullptr;
    cap.erase = impl_->coreReady && impl_->editorErase != nullptr;
    cap.copyPaste = impl_->coreReady
        && impl_->editorCopy != nullptr && impl_->editorPaste != nullptr;
    cap.duplicate = impl_->coreReady
        && impl_->editorCopy != nullptr && impl_->editorPaste != nullptr
        && impl_->editorTransform != nullptr
        && impl_->editorGetSelection != nullptr;
    cap.style = impl_->coreReady && impl_->editorApplyStyle != nullptr;
    cap.convert = impl_->coreReady && impl_->editorConvert != nullptr;
    return cap;
}

namespace {

// How many strokes have a different first or last point.
int movedStrokes(std::vector<float> const& before,
        std::vector<float> const& after) {
    if (before.size() != after.size())
        return -1;
    int moved = 0;
    for (size_t i = 0; i + 3 < before.size(); i += 4) {
        for (size_t k = 0; k < 4; ++k) {
            if (std::fabs(before[i + k] - after[i + k]) > 1e-3f) {
                ++moved;
                break;
            }
        }
    }
    return moved;
}

} // namespace

bool Engine::execute(
        FirmwareApi& api,
        agent_bridge::Services const& services,
        QWidget* notebook,
        QPoint const& pageOrigin,
        QJsonObject const& request,
        QJsonObject* response,
        QString* errorCode,
        QString* errorDetail,
        StrokeProbe const& probe) const {
    if (!impl_->coreReady) {
        *errorCode = QLatin1String("unavailable");
        *errorDetail = QLatin1String("selection");
        return false;
    }
    void* const editor = notebook_widget::notePadEditor(notebook);
    if (!editor) {
        *errorCode = QLatin1String("not-usable");
        *errorDetail = QLatin1String("no-editor");
        return false;
    }

    QString const action = request.value(QLatin1String("action")).toString();
    if (action.isEmpty()) {
        *errorCode = QLatin1String("bad-selection-action");
        return false;
    }

    // Clear active UI selection without needing a target selector.
    if (action == QLatin1String("clear")) {
        try {
            impl_->editorSetSelection(editor, SharedContentSelection());
            refreshNotebook(api, notebook);
            response->insert(QLatin1String("action"), action);
            response->insert(QLatin1String("cleared"), true);
            return true;
        } catch (...) {
            *errorCode = QLatin1String("selection-failed");
            *errorDetail = QLatin1String("clear threw");
            return false;
        }
    }

    // Paste from MyScript clipboard at view coordinates (x, y).
    if (action == QLatin1String("paste")) {
        if (!impl_->editorPaste) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-paste");
            return false;
        }
        double x = 0.0;
        double y = 0.0;
        if (request.contains(QLatin1String("at"))) {
            if (!parsePointArray(request.value(QLatin1String("at")).toArray(), &x, &y)) {
                *errorCode = QLatin1String("bad-paste");
                *errorDetail = QLatin1String("at must be [x, y]");
                return false;
            }
        } else if (request.contains(QLatin1String("x"))
                && request.contains(QLatin1String("y"))) {
            if (!parseFiniteDouble(request.value(QLatin1String("x")), &x)
                    || !parseFiniteDouble(request.value(QLatin1String("y")), &y)) {
                *errorCode = QLatin1String("bad-paste");
                *errorDetail = QLatin1String("x and y must be numbers");
                return false;
            }
        } else {
            *errorCode = QLatin1String("bad-paste");
            *errorDetail = QLatin1String("paste requires at:[x,y] or x,y");
            return false;
        }
        float const localX = static_cast<float>(x - pageOrigin.x());
        float const localY = static_cast<float>(y - pageOrigin.y());
        try {
            impl_->editorPaste(editor, localX, localY);
            refreshNotebook(api, notebook);
            response->insert(QLatin1String("action"), action);
            response->insert(QLatin1String("pasted"), true);
            QJsonArray at;
            at.append(x);
            at.append(y);
            response->insert(QLatin1String("at"), at);
            return true;
        } catch (...) {
            *errorCode = QLatin1String("paste-failed");
            *errorDetail = QLatin1String("clipboard empty or backend does not support paste");
            return false;
        }
    }

    // Every remaining action needs the current Part, Page, and view transform.
    SharedPart const part = api.editorGetPart(editor);
    SharedRenderer const renderer = api.editorGetRenderer(editor);
    if (!part || !renderer) {
        *errorCode = QLatin1String("not-usable");
        *errorDetail = QLatin1String("no-part-or-renderer");
        return false;
    }
    RendererViewTransformOpaque const rawView =
        api.rendererGetViewTransform(renderer.get());
    Affine2D const viewFromModel = Affine2D::fromViewTransform(rawView);
    Affine2D modelFromView;
    if (!viewFromModel.invert(&modelFromView)) {
        *errorCode = QLatin1String("selection-failed");
        *errorDetail = QLatin1String("non-invertible view transform");
        return false;
    }

    PageBox page(api);
    api.partGetPage(page.bytes, part.get());
    page.constructed = true;

    CoreSelectionBox coreSel;
    SharedContentSelection contentSel;
    bool usedCurrent = false;
    bool empty = true;
    int strokeCount = -1;
    RectD boxBefore;

    try {
        if (!impl_->buildTargetSelection(
                api, services, notebook, editor, part, page,
                viewFromModel, modelFromView, pageOrigin, request,
                &coreSel, &contentSel, &usedCurrent, &empty,
                &strokeCount, &boxBefore, errorCode, errorDetail)) {
            return false;
        }
    } catch (...) {
        *errorCode = QLatin1String("selection-failed");
        *errorDetail = QLatin1String("building selection threw");
        return false;
    }

    response->insert(QLatin1String("action"), action);
    response->insert(QLatin1String("empty"), empty);
    if (strokeCount >= 0)
        response->insert(QLatin1String("stroke_count"), strokeCount);
    if (boxBefore.valid)
        response->insert(QLatin1String("box"), rectJson(boxBefore));

    if (action == QLatin1String("inspect") || action == QLatin1String("select")) {
        bool const show = request.value(QLatin1String("show")).toBool(false);
        if (show) {
            try {
                impl_->editorSetSelection(
                    editor, empty ? SharedContentSelection() : contentSel);
                refreshNotebook(api, notebook);
                response->insert(QLatin1String("shown"), !empty);
            } catch (...) {
                *errorCode = QLatin1String("selection-failed");
                *errorDetail = QLatin1String("setSelection threw");
                return false;
            }
        }
        return true;
    }

    if (empty || !contentSel) {
        *errorCode = QLatin1String("empty-selection");
        return false;
    }

    if (action == QLatin1String("delete") || action == QLatin1String("erase")) {
        if (!impl_->editorErase) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-erase");
            return false;
        }
        try {
            impl_->editorErase(editor, contentSel);
            refreshNotebook(api, notebook);
            response->insert(QLatin1String("deleted"), true);
            return true;
        } catch (...) {
            *errorCode = QLatin1String("erase-failed");
            return false;
        }
    }

    if (action == QLatin1String("copy")) {
        if (!impl_->editorCopy) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-copy");
            return false;
        }
        try {
            // Copy works on the active selection's content, like transform.
            SharedContentSelection active = contentSel;
            if (!usedCurrent) {
                impl_->editorSetSelection(editor, contentSel);
                active = impl_->editorGetSelection(editor);
            }
            if (!active) {
                *errorCode = QLatin1String("copy-failed");
                *errorDetail = QLatin1String(
                    "the notebook did not adopt the selection");
                return false;
            }
            impl_->editorCopy(editor, active);
            if (!usedCurrent)
                impl_->editorSetSelection(editor, SharedContentSelection());
            refreshNotebook(api, notebook);
            response->insert(QLatin1String("copied"), true);
            return true;
        } catch (...) {
            *errorCode = QLatin1String("copy-failed");
            return false;
        }
    }

    if (action == QLatin1String("move")
            || action == QLatin1String("resize")
            || action == QLatin1String("transform")) {
        if (!capabilities().transform) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-transform");
            return false;
        }
        Affine2D viewM;
        if (!impl_->computeViewTransform(
                request, boxBefore, pageOrigin,
                action == QLatin1String("move"),
                &viewM, errorCode, errorDetail)) {
            return false;
        }
        Affine2D const modelM = Affine2D::multiply(
            modelFromView, Affine2D::multiply(viewM, viewFromModel));

        // The backend moves the content nodes of its own active selection;
        // a selection built here carries none, and transforming it does
        // nothing. So make it the active selection and transform the one
        // the editor hands back (device run 2026-12-07).
        SharedContentSelection target = contentSel;
        if (!usedCurrent) {
            try {
                impl_->editorSetSelection(editor, contentSel);
                target = impl_->editorGetSelection(editor);
            } catch (...) {
                target = SharedContentSelection();
            }
            RectD adopted;
            try {
                if (target) {
                    adopted = mapModelBoxToScreen(
                        impl_->contentSelectionGetBox(target.get()),
                        viewFromModel, pageOrigin);
                }
            } catch (...) {
            }
            if (!adopted.valid
                    || std::fabs(adopted.x - boxBefore.x) > 6.0
                    || std::fabs(adopted.y - boxBefore.y) > 6.0
                    || std::fabs(adopted.w - boxBefore.w) > 6.0
                    || std::fabs(adopted.h - boxBefore.h) > 6.0) {
                try {
                    impl_->editorSetSelection(
                        editor, SharedContentSelection());
                } catch (...) {
                }
                *errorCode = QLatin1String("transform-failed");
                *errorDetail =
                    QLatin1String("the notebook did not adopt the selection");
                return false;
            }
        }
        std::vector<float> anchorsBefore;
        bool const probed = probe.fn
            && probe.fn(probe.context, &anchorsBefore);
        try {
            impl_->editorTransform(
                editor, target, modelM.toGraphicsTransform());
        } catch (...) {
            // No fallback: applying the transform through the page's
            // selection would skip the backend's model update and locks.
            *errorCode = QLatin1String("transform-failed");
            *errorDetail = QLatin1String("backend rejected transform");
            return false;
        }
        std::vector<float> anchorsAfter;
        int const moved = probed && probe.fn(probe.context, &anchorsAfter)
            ? movedStrokes(anchorsBefore, anchorsAfter) : -1;
        if (moved == 0) {
            refreshNotebook(api, notebook);
            *errorCode = QLatin1String("transform-noop");
            return false;
        }
        if (moved > 0 && strokeCount >= 0 && moved > strokeCount) {
            // The engine moved the whole ink group the selection is part
            // of. Put it back and say so.
            bool reverted = false;
            Affine2D inverse;
            if (modelM.invert(&inverse)) {
                try {
                    SharedContentSelection const again =
                        impl_->editorGetSelection(editor);
                    if (again) {
                        impl_->editorTransform(
                            editor, again, inverse.toGraphicsTransform());
                        std::vector<float> anchorsBack;
                        if (probe.fn(probe.context, &anchorsBack)) {
                            int worst = 0;
                            if (anchorsBack.size() == anchorsBefore.size()) {
                                for (size_t i = 0;
                                        i < anchorsBack.size(); ++i) {
                                    if (std::fabs(anchorsBack[i]
                                            - anchorsBefore[i]) > 0.05f)
                                        ++worst;
                                }
                                reverted = worst == 0;
                            }
                        }
                    }
                } catch (...) {
                }
            }
            try {
                impl_->editorSetSelection(editor, SharedContentSelection());
            } catch (...) {
            }
            refreshNotebook(api, notebook);
            *errorCode = QLatin1String("partial-group");
            *errorDetail = QString::number(strokeCount)
                + QLatin1String(" selected, ") + QString::number(moved)
                + QLatin1String(reverted
                    ? " in the ink group; moved back"
                    : " in the ink group; NOT moved back");
            return false;
        }

        response->insert(QLatin1String("box_before"), rectJson(boxBefore));
        response->insert(QLatin1String("method"), QLatin1String("editor"));
        if (moved >= 0)
            response->insert(QLatin1String("strokes_moved"), moved);
        // The edit is already applied; a failed read-back must not turn the
        // reply into an error.
        try {
            SharedContentSelection const after =
                impl_->editorGetSelection(editor);
            if (after) {
                RectD const afterBox = mapModelBoxToScreen(
                    impl_->contentSelectionGetBox(after.get()),
                    viewFromModel, pageOrigin);
                response->insert(QLatin1String("box_after"), rectJson(afterBox));
                response->insert(QLatin1String("box"), rectJson(afterBox));
            }
            if (!usedCurrent
                    && !request.value(QLatin1String("show")).toBool(false)) {
                impl_->editorSetSelection(editor, SharedContentSelection());
            }
        } catch (...) {
        }
        refreshNotebook(api, notebook);
        return true;
    }

    if (action == QLatin1String("duplicate")) {
        if (!capabilities().duplicate) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-duplicate");
            return false;
        }
        if (usedCurrent || !coreSel.constructed) {
            *errorCode = QLatin1String("bad-selector");
            *errorDetail = QLatin1String("duplicate requires box, polygon, circle, layer, or all");
            return false;
        }
        bool const hasTransformParams =
            request.contains(QLatin1String("dx"))
            || request.contains(QLatin1String("dy"))
            || request.contains(QLatin1String("to"))
            || request.contains(QLatin1String("center_to"))
            || request.contains(QLatin1String("to_box"))
            || request.contains(QLatin1String("scale"))
            || request.contains(QLatin1String("sx"))
            || request.contains(QLatin1String("sy"))
            || request.contains(QLatin1String("rotate"));
        Affine2D modelM = Affine2D::identity();
        if (hasTransformParams) {
            Affine2D viewM;
            if (!impl_->computeViewTransform(
                    request, boxBefore, pageOrigin, false,
                    &viewM, errorCode, errorDetail)) {
                return false;
            }
            modelM = Affine2D::multiply(
                modelFromView, Affine2D::multiply(viewM, viewFromModel));
        }
        // Through the editor, as the stock copy and paste do: copy the
        // selection, paste it at the original's centre, then move the pasted
        // ink (which the editor leaves selected) to where it was asked for.
        try {
            impl_->editorSetSelection(editor, contentSel);
            SharedContentSelection const active =
                impl_->editorGetSelection(editor);
            if (!active) {
                *errorCode = QLatin1String("duplicate-failed");
                *errorDetail = QLatin1String("selection not adopted");
                return false;
            }
            impl_->editorCopy(editor, active);
        } catch (...) {
            *errorCode = QLatin1String("duplicate-failed");
            *errorDetail = QLatin1String("copy");
            return false;
        }
        try {
            impl_->editorPaste(
                editor,
                static_cast<float>(
                    boxBefore.x + boxBefore.w / 2.0 - pageOrigin.x()),
                static_cast<float>(
                    boxBefore.y + boxBefore.h / 2.0 - pageOrigin.y()));
        } catch (...) {
            *errorCode = QLatin1String("duplicate-failed");
            *errorDetail = QLatin1String("paste");
            return false;
        }
        response->insert(QLatin1String("duplicated"), true);
        response->insert(QLatin1String("box_before"), rectJson(boxBefore));
        // From here the copy exists; report what could not be done instead
        // of failing.
        try {
            SharedContentSelection const pasted =
                impl_->editorGetSelection(editor);
            RectD pastedBox;
            if (pasted) {
                SelectionBox const mbox =
                    impl_->contentSelectionGetBox(pasted.get());
                if (mbox.width > 0.0f || mbox.height > 0.0f) {
                    pastedBox = mapModelBoxToScreen(
                        mbox, viewFromModel, pageOrigin);
                }
            }
            if (!pastedBox.valid) {
                response->insert(QLatin1String("placed"),
                    QLatin1String("at-original-centre"));
            } else {
                Affine2D align = Affine2D::identity();
                align.x0 = (boxBefore.x + boxBefore.w / 2.0)
                    - (pastedBox.x + pastedBox.w / 2.0);
                align.y0 = (boxBefore.y + boxBefore.h / 2.0)
                    - (pastedBox.y + pastedBox.h / 2.0);
                Affine2D viewM = align;
                if (hasTransformParams) {
                    Affine2D requested;
                    QString ignoredCode;
                    QString ignoredDetail;
                    if (impl_->computeViewTransform(
                            request, boxBefore, pageOrigin, false,
                            &requested, &ignoredCode, &ignoredDetail)) {
                        viewM = Affine2D::multiply(requested, align);
                    }
                }
                modelM = Affine2D::multiply(
                    modelFromView, Affine2D::multiply(viewM, viewFromModel));
                impl_->editorTransform(
                    editor, pasted, modelM.toGraphicsTransform());
                SharedContentSelection const moved =
                    impl_->editorGetSelection(editor);
                if (moved) {
                    RectD const afterBox = mapModelBoxToScreen(
                        impl_->contentSelectionGetBox(moved.get()),
                        viewFromModel, pageOrigin);
                    response->insert(
                        QLatin1String("box_after"), rectJson(afterBox));
                    response->insert(QLatin1String("box"), rectJson(afterBox));
                }
                response->insert(QLatin1String("placed"),
                    QLatin1String("as-requested"));
            }
        } catch (...) {
            response->insert(QLatin1String("placed"),
                QLatin1String("at-original-centre"));
        }
        refreshNotebook(api, notebook);
        return true;
    }

    if (action == QLatin1String("restyle")) {
        if (!capabilities().style) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-style");
            return false;
        }
        QString const style = request.value(QLatin1String("style")).toString();
        if (style.isEmpty() || style.size() > 1024) {
            *errorCode = QLatin1String("bad-style");
            return false;
        }
        QByteArray const utf8 = style.toUtf8();
        try {
            ScopedIInkString iinkStyle(api, utf8.constData());
            if (!iinkStyle.value.impl) {
                *errorCode = QLatin1String("style-failed");
                return false;
            }
            impl_->editorApplyStyle(editor, contentSel, iinkStyle.value);
            refreshNotebook(api, notebook);
            response->insert(QLatin1String("restyled"), true);
            response->insert(QLatin1String("style"), style);
            return true;
        } catch (...) {
            *errorCode = QLatin1String("style-failed");
            return false;
        }
    }

    if (action == QLatin1String("convert")) {
        if (!capabilities().convert) {
            *errorCode = QLatin1String("unavailable");
            *errorDetail = QLatin1String("selection-convert");
            return false;
        }
        QString const target = request.value(QLatin1String("state"))
            .toString(QLatin1String("digital-edit"));
        int stateValue = kConversionStateDigitalEdit;
        if (target == QLatin1String("digital-edit")) {
            stateValue = kConversionStateDigitalEdit;
        } else if (target == QLatin1String("digital-publish")) {
            stateValue = kConversionStateDigitalPublish;
        } else if (target == QLatin1String("handwriting")) {
            stateValue = kConversionStateHandwriting;
        } else {
            *errorCode = QLatin1String("bad-convert-state");
            return false;
        }
        try {
            // As for transform: convert acts on the active selection.
            SharedContentSelection active = contentSel;
            if (!usedCurrent) {
                impl_->editorSetSelection(editor, contentSel);
                active = impl_->editorGetSelection(editor);
                if (!active) {
                    *errorCode = QLatin1String("convert-failed");
                    *errorDetail = QLatin1String(
                        "the notebook did not adopt the selection");
                    return false;
                }
            }
            impl_->editorConvert(editor, active, stateValue);
            refreshNotebook(api, notebook);
            response->insert(QLatin1String("converted"), true);
            response->insert(QLatin1String("state"), target);
            return true;
        } catch (...) {
            *errorCode = QLatin1String("convert-failed");
            return false;
        }
    }

    *errorCode = QLatin1String("bad-selection-action");
    return false;
}

} // namespace agent_selection
} // namespace cnt
