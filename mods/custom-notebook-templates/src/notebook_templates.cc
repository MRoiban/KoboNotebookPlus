#include "notebook_templates.h"

#include "firmware_api.h"
#include "firmware_resolver.h"
#include "notebook_widget.h"
#include "plugin_runtime.h"
#include "plugin_state.h"
#include "settings.h"
#include "templates.h"

#include <NickelHook.h>

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QObject>
#include <QSaveFile>
#include <QString>
#include <QVariant>

#include <cstdint>
#include <dlfcn.h>
#include <string>

namespace cnt {
namespace notebook_templates {
namespace {

char const kSettingsRoot[] =
    "/mnt/onboard/.kobo/iink/custom-notebook-templates/templates/";
char const kNotebookTemplatesPath[] =
    "/mnt/onboard/.kobo/iink/custom-notebook-templates/templates/notebook-templates.json";
qint64 const kMaximumSettingsBytes = 256 * 1024;
int const kMaximumTrackedNotebooks = 512;

// Pinned libiinknote.so symbols (byte-identical on 4.38.23697 and 4.38.23852).
char const kSetBackgroundTypeSymbol[] =
    "_ZN17IInkNotePadWidget17setBackgroundTypeERK7QString";
uintptr_t const kSetBackgroundTypeVma = 0x5b9fc;
// Callers in libiinknote.so that represent an explicit user selection in the
// "Change page background" picker (excluding the partChanged lambda at
// 0x5bea4, which merely loads each page's existing background on navigation).
uintptr_t const kSelectBackgroundLambdaReturnVma = 0x5c018;
uintptr_t const kSetBackgroundMetaCallReturnVma = 0x65362;

char const kOnContentChangedSymbol[] =
    "_ZN17IInkNotePadWidget16onContentChangedESt10shared_ptrIN8myscript4iink6EditorEE";
uintptr_t const kOnContentChangedVma = 0x64cd4;

// Pinned libiink.so metadata symbols (byte-identical on 4.38.23697 and
// 4.38.23852): the same methods stock onContentChanged/setBackgroundType call.
char const kPartGetMetadataSymbol[] =
    "_ZN8myscript4iink15ContentPartImpl11getMetadataEv";
uintptr_t const kPartGetMetadataVma = 0x3f687c;
char const kPartSetMetadataSymbol[] =
    "_ZN8myscript4iink15ContentPartImpl11setMetadataESt10shared_ptrINS0_12ParameterSetEE";
uintptr_t const kPartSetMetadataVma = 0x3f71c0;
char const kParameterSetGetStringSymbol[] =
    "_ZNK8myscript4iink16ParameterSetImpl9getStringERKNS0_6StringES4_";
uintptr_t const kParameterSetGetStringVma = 0x495258;
char const kParameterSetSetStringSymbol[] =
    "_ZN8myscript4iink16ParameterSetImpl9setStringERKNS0_6StringES4_";
uintptr_t const kParameterSetSetStringVma = 0x492e20;

union SetBackgroundTypeHookAddress {
    SetBackgroundType function;
    void* pointer;
};

union OnContentChangedHookAddress {
    OnContentChanged function;
    void* pointer;
};

struct ScopedIInkString {
    IInkStringStorage value;

    ScopedIInkString(FirmwareApi& firmware, char const* utf8) {
        value.impl = nullptr;
        if (firmware.iinkStringCtor && utf8)
            firmware.iinkStringCtor(&value, utf8);
    }

    ~ScopedIInkString() {
        delete value.impl;
    }
};

QString canonicalNotebookPath(QString const& notebookPath) {
    if (notebookPath.isEmpty())
        return QString();
    QString const canonical = QFileInfo(notebookPath).canonicalFilePath();
    return canonical.isEmpty() ? QDir::cleanPath(notebookPath) : canonical;
}

bool isNonTemplateBackground(QString const& id) {
    return id.isEmpty()
        || id.startsWith(QLatin1String("Custom_Cover_"))
        || templates::agentBackgroundId(id);
}

bool isKnownBackground(FirmwareApi const& firmware, QString const& id) {
    if (id == QLatin1String("None"))
        return true;
    return firmware.rendererMap && firmware.rendererMap->contains(id);
}

void ensureLoaded(RuntimeState& state) {
    if (state.loaded)
        return;
    state.loaded = true;
    QFile file((QLatin1String(kNotebookTemplatesPath)));
    QFileInfo const info(file);
    if (!info.exists())
        return;
    if (!info.isFile() || info.size() <= 0 || info.size() > kMaximumSettingsBytes) {
        trace("notebook-template: saved map has invalid size; ignoring");
        return;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        trace("notebook-template: saved map unreadable; ignoring");
        return;
    }
    QJsonParseError parseError;
    QJsonDocument const doc = QJsonDocument::fromJson(file.readAll(), &parseError);
    file.close();
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        trace("notebook-template: saved map malformed; ignoring");
        return;
    }
    QJsonObject const map =
        doc.object().value(QLatin1String("templates")).toObject();
    int loaded = 0;
    for (QJsonObject::const_iterator it = map.constBegin();
            it != map.constEnd() && loaded < kMaximumTrackedNotebooks; ++it) {
        QString const key = it.key();
        QString const value = it.value().toString();
        if (key.isEmpty() || value.isEmpty() || value.size() > 64)
            continue;
        state.templatesByNotebook.insert(key, value);
        ++loaded;
    }
    trace(QLatin1String("notebook-template: loaded count=")
        + QString::number(loaded));
}

bool persist(RuntimeState const& state) {
    QDir root;
    if (!root.mkpath(QLatin1String(kSettingsRoot))) {
        trace("notebook-template: settings directory unavailable");
        return false;
    }
    QSaveFile file((QLatin1String(kNotebookTemplatesPath)));
    if (!file.open(QIODevice::WriteOnly)) {
        trace("notebook-template: settings file could not be opened");
        return false;
    }
    QJsonObject map;
    for (QMap<QString, QString>::const_iterator it =
            state.templatesByNotebook.constBegin();
            it != state.templatesByNotebook.constEnd(); ++it) {
        map.insert(it.key(), it.value());
    }
    QJsonObject rootObject;
    rootObject.insert(QLatin1String("templates"), map);
    QByteArray bytes = QJsonDocument(rootObject).toJson(QJsonDocument::Compact);
    bytes.append('\n');
    if (file.write(bytes) != bytes.size() || !file.commit()) {
        trace("notebook-template: settings commit failed");
        return false;
    }
    return true;
}

QString readPartBackground(
        RuntimeState const& state,
        FirmwareApi& firmware,
        SharedPart const& part) {
    if (!part || !state.partGetMetadata || !state.parameterSetGetString
            || !firmware.iinkStringCtor || !firmware.iinkStringToStdString) {
        return QString();
    }
    try {
        SharedParameterSet const meta = state.partGetMetadata(part.get());
        if (!meta)
            return QString();
        ScopedIInkString key(firmware, "kobo.backgroundType");
        ScopedIInkString fallback(firmware, "");
        if (!key.value.impl || !fallback.value.impl)
            return QString();
        IInkStringStorage out = {nullptr};
        state.parameterSetGetString(&out, meta.get(), key.value, fallback.value);
        if (!out.impl)
            return QString();
        std::string utf8;
        firmware.iinkStringToStdString(&utf8, &out);
        delete out.impl;
        return QString::fromUtf8(utf8.data(), static_cast<int>(utf8.size()));
    } catch (...) {
        return QString();
    }
}

bool writePartBackground(
        RuntimeState const& state,
        FirmwareApi& firmware,
        SharedPart const& part,
        QString const& backgroundId) {
    if (!part || backgroundId.isEmpty()
            || !state.partGetMetadata || !state.partSetMetadata
            || !state.parameterSetSetString || !firmware.iinkStringCtor) {
        return false;
    }
    try {
        SharedParameterSet const meta = state.partGetMetadata(part.get());
        if (!meta)
            return false;
        QByteArray const utf8 = backgroundId.toUtf8();
        ScopedIInkString key(firmware, "kobo.backgroundType");
        ScopedIInkString value(firmware, utf8.constData());
        if (!key.value.impl || !value.value.impl)
            return false;
        state.parameterSetSetString(meta.get(), key.value, value.value);
        state.partSetMetadata(part.get(), meta);
        return true;
    } catch (...) {
        return false;
    }
}

QString nearestCleanTemplateBeforeIndex(
        RuntimeState const& state,
        FirmwareApi& firmware,
        SharedPackage const& package,
        int startIndex) {
    if (!package || !firmware.packageGetPart)
        return QLatin1String("None");
    for (int i = startIndex; i >= 0; --i) {
        SharedPart const candidate = firmware.packageGetPart(package.get(), i);
        if (!candidate)
            continue;
        QString const bg = readPartBackground(state, firmware, candidate);
        if (!isNonTemplateBackground(bg) && isKnownBackground(firmware, bg))
            return bg;
    }
    return QLatin1String("None");
}

void setBackgroundTypeHook(void* widget, QString const& type) {
    FirmwareApi& firmware = firmwareApi();
    if (!firmware.setBackgroundTypeOriginal)
        return;
    firmware.setBackgroundTypeOriginal(widget, type);
    if (!widget || hookState().renderVolumeDepth > 0)
        return;
    uintptr_t const base = firmware.iinknoteBase;
    if (!base)
        return;
    uintptr_t const caller = reinterpret_cast<uintptr_t>(
        __builtin_return_address(0)) & ~uintptr_t(1);
    bool const fromPicker =
        caller == base + kSelectBackgroundLambdaReturnVma
        || caller == base + kSetBackgroundMetaCallReturnVma;
    if (!fromPicker)
        return;
    QObject* const object = reinterpret_cast<QObject*>(widget);
    if (!notebook_widget::isNotebookWidget(object)
            || object->property("_cnt_cover_picker_active").toBool()) {
        return;
    }
    if (isNonTemplateBackground(type) || !firmware.widgetFilePath)
        return;
    try {
        QString const path = firmware.widgetFilePath(widget);
        if (rememberNotebookTemplate(
                pluginState().notebookTemplates, path, type)) {
            trace(QLatin1String("notebook-template: picker updated template=")
                + type);
        }
    } catch (...) {
    }
}

void onContentChangedHook(void* widget, SharedEditor editor) {
    RuntimeState& state = pluginState().notebookTemplates;
    if (!state.onContentChangedOriginal)
        return;
    FirmwareApi& firmware = firmwareApi();
    SharedPackage package;
    int countBefore = -1;
    if (widget && editor
            && firmware.editorGetPart
            && firmware.partGetPackage
            && firmware.packagePartCount) {
        try {
            SharedPart const part = firmware.editorGetPart(editor.get());
            if (part) {
                package = firmware.partGetPackage(part.get());
                if (package)
                    countBefore = firmware.packagePartCount(package.get());
            }
        } catch (...) {
            package.reset();
            countBefore = -1;
        }
    }

    state.onContentChangedOriginal(widget, editor);

    // Hot path: strokes that do not append a new page return immediately with
    // zero disk I/O and no metadata queries.
    if (countBefore < 1 || !package
            || !firmware.packagePartCount
            || !firmware.packageGetPart
            || !firmware.widgetFilePath) {
        return;
    }
    try {
        int const countAfter = firmware.packagePartCount(package.get());
        if (countAfter != countBefore + 1)
            return;
        SharedPart const newPart =
            firmware.packageGetPart(package.get(), countAfter - 1);
        if (!newPart)
            return;
        QString const currentBg = readPartBackground(state, firmware, newPart);
        QString const filePath = firmware.widgetFilePath(widget);
        QString target = savedNotebookTemplate(state, filePath);
        if (!target.isEmpty() && !isKnownBackground(firmware, target))
            target.clear();
        if (target.isEmpty() && templates::agentBackgroundId(currentBg)) {
            target = nearestCleanTemplateBeforeIndex(
                state, firmware, package, countBefore - 1);
        }
        if (target.isEmpty() || target == currentBg)
            return;
        // No save here: this runs inside Nickel's content-changed slot, often
        // while the engine is still busy. The metadata is written with the
        // notebook's next stock save (closing the notebook saves it).
        if (writePartBackground(state, firmware, newPart, target)) {
            trace(QLatin1String("notebook-template: new page ")
                + QString::number(countAfter)
                + QLatin1String(" background ") + currentBg
                + QLatin1String(" -> ") + target);
        }
    } catch (...) {
        trace("notebook-template: new-page override threw; stock preserved");
    }
}

} // namespace

bool installHooks(void* iinknoteHandle) {
    RuntimeState& state = pluginState().notebookTemplates;
    if (state.hooksReady)
        return true;
    FirmwareApi& firmware = firmwareApi();
    if (!iinknoteHandle || !firmware.setBackgroundTypeOriginal
            || !firmware.widgetFilePath || !firmware.editorGetPart
            || !firmware.partGetPackage || !firmware.packagePartCount
            || !firmware.packageGetPart || !firmware.iinkStringCtor
            || !firmware.iinkStringToStdString) {
        trace("notebook-template: prerequisites unavailable; hooks not installed");
        return false;
    }

    void* const iinkHandle = dlopen("libiink.so", RTLD_LAZY | RTLD_NOLOAD);
    if (!iinkHandle) {
        trace("notebook-template: libiink unavailable; hooks not installed");
        return false;
    }

    PartGetMetadata partGetMeta = nullptr;
    PartSetMetadata partSetMeta = nullptr;
    ParameterSetGetString paramGetStr = nullptr;
    ParameterSetSetString paramSetStr = nullptr;
    OnContentChanged resolvedOnContentChanged = nullptr;
    bool const symbolsOk =
        resolvePinned(iinkHandle, kPartGetMetadataSymbol,
            kPartGetMetadataVma, &partGetMeta)
        && resolvePinned(iinkHandle, kPartSetMetadataSymbol,
            kPartSetMetadataVma, &partSetMeta)
        && resolvePinned(iinkHandle, kParameterSetGetStringSymbol,
            kParameterSetGetStringVma, &paramGetStr)
        && resolvePinned(iinkHandle, kParameterSetSetStringSymbol,
            kParameterSetSetStringVma, &paramSetStr)
        && resolvePinned(iinknoteHandle, kOnContentChangedSymbol,
            kOnContentChangedVma, &resolvedOnContentChanged);
    dlclose(iinkHandle);
    if (!symbolsOk) {
        trace("notebook-template: pinned symbol validation failed; hooks not installed");
        return false;
    }

    state.partGetMetadata = partGetMeta;
    state.partSetMetadata = partSetMeta;
    state.parameterSetGetString = paramGetStr;
    state.parameterSetSetString = paramSetStr;
    state.onContentChangedOriginal = resolvedOnContentChanged;

    SetBackgroundTypeHookAddress bgReplacement;
    bgReplacement.function = setBackgroundTypeHook;
    void* const originalSetBg = nh_dlhook(
        iinknoteHandle, kSetBackgroundTypeSymbol, bgReplacement.pointer);
    if (!pointerMatchesVma(originalSetBg, kSetBackgroundTypeVma)) {
        trace("notebook-template: setBackgroundType hook mismatch");
        return false;
    }
    firmware.setBackgroundTypeOriginal =
        reinterpret_cast<SetBackgroundType>(originalSetBg);

    OnContentChangedHookAddress ccReplacement;
    ccReplacement.function = onContentChangedHook;
    void* const originalOnContentChanged = nh_dlhook(
        iinknoteHandle, kOnContentChangedSymbol, ccReplacement.pointer);
    if (!pointerMatchesVma(originalOnContentChanged, kOnContentChangedVma)) {
        // Restore setBackgroundType hook if the second hook fails.
        nh_dlhook(iinknoteHandle, kSetBackgroundTypeSymbol, originalSetBg);
        trace("notebook-template: onContentChanged hook mismatch; rolled back");
        return false;
    }
    state.onContentChangedOriginal =
        reinterpret_cast<OnContentChanged>(originalOnContentChanged);
    state.hooksReady = true;
    ensureLoaded(state);
    trace("notebook-template: picker and new-page hooks installed");
    return true;
}

QString savedNotebookTemplate(RuntimeState& state, QString const& notebookPath) {
    ensureLoaded(state);
    QString const key = canonicalNotebookPath(notebookPath);
    if (key.isEmpty())
        return QString();
    return state.templatesByNotebook.value(key);
}

bool rememberNotebookTemplate(
        RuntimeState& state,
        QString const& notebookPath,
        QString const& templateId) {
    ensureLoaded(state);
    QString const key = canonicalNotebookPath(notebookPath);
    if (key.isEmpty() || templateId.isEmpty() || templateId.size() > 64)
        return false;
    if (state.templatesByNotebook.value(key) == templateId)
        return true;
    if (!state.templatesByNotebook.contains(key)
            && state.templatesByNotebook.size() >= kMaximumTrackedNotebooks) {
        trace("notebook-template: tracked notebook limit reached");
        return false;
    }
    state.templatesByNotebook.insert(key, templateId);
    return persist(state);
}

QString effectiveNotebookTemplate(
        RuntimeState& state,
        FirmwareApi& firmware,
        QObject* notebook) {
    if (!notebook || !firmware.widgetFilePath)
        return QString();
    QString const path = firmware.widgetFilePath(notebook);
    QString const saved = savedNotebookTemplate(state, path);
    if (!saved.isEmpty() && isKnownBackground(firmware, saved))
        return saved;
    return cleanBaseTemplate(state, firmware, notebook);
}

QString cleanBaseTemplate(
        RuntimeState& state,
        FirmwareApi& firmware,
        QObject* notebook) {
    if (!notebook)
        return QLatin1String("None");
    if (firmware.widgetFilePath) {
        QString const saved = savedNotebookTemplate(
            state, firmware.widgetFilePath(notebook));
        if (!isNonTemplateBackground(saved) && isKnownBackground(firmware, saved))
            return saved;
    }
    void* const bgWidget = notebook_widget::notePadBackgroundWidget(notebook);
    if (bgWidget && firmware.backgroundType) {
        QString const current = firmware.backgroundType(bgWidget);
        if (!isNonTemplateBackground(current)
                && isKnownBackground(firmware, current)) {
            return current;
        }
    }
    void* const editor = notebook_widget::notePadEditor(notebook);
    if (editor && firmware.editorGetPart && firmware.partGetPackage
            && firmware.packageIndexOfPart) {
        try {
            SharedPart const part = firmware.editorGetPart(editor);
            SharedPackage const package = part
                ? firmware.partGetPackage(part.get()) : SharedPackage();
            int const index = package
                ? firmware.packageIndexOfPart(package.get(), part) : -1;
            if (package && index >= 0) {
                return nearestCleanTemplateBeforeIndex(
                    state, firmware, package, index - 1);
            }
        } catch (...) {
        }
    }
    return QLatin1String("None");
}

QString captureInitialTemplateIfUnset(
        RuntimeState& state,
        FirmwareApi& firmware,
        QObject* notebook) {
    if (!notebook || !firmware.widgetFilePath)
        return QString();
    QString const path = firmware.widgetFilePath(notebook);
    QString const existing = savedNotebookTemplate(state, path);
    if (!existing.isEmpty() && isKnownBackground(firmware, existing))
        return existing;
    QString const base = cleanBaseTemplate(state, firmware, notebook);
    if (!base.isEmpty())
        rememberNotebookTemplate(state, path, base);
    return base;
}

} // namespace notebook_templates
} // namespace cnt
