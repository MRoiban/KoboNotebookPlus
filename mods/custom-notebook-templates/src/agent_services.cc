#include "agent_bridge.h"

#include "firmware_api.h"
#include "layers_menu.h"
#include "notebook_templates.h"
#include "notebook_widget.h"
#include "pages.h"
#include "plugin_state.h"
#include "templates.h"
#include "plugin_runtime.h"

#include <QFileInfo>
#include <QObject>
#include <QWidget>

namespace cnt {
namespace agent_bridge {
namespace {

layers_menu::Dependencies layerDependencies() {
    layers_preview::Dependencies const preview = {
        &firmwareApi(),
        &layerState(),
        &coverState(),
        layerToolRoutingOperations(),
        layerPreviewPins()
    };
    layers_menu::Dependencies const menu = {preview, layerMenuPins()};
    return menu;
}

bool pageInfo(QObject* notebook, int* index, int* count) {
    try {
        pages::PageContext context;
        QString error;
        if (!pages::loadPageContext(
                firmwareApi(), notebook, maximumNotebookPages(),
                &context, &error)) {
            return false;
        }
        *index = context.index;
        *count = context.count;
        return true;
    } catch (...) {
        return false;
    }
}

bool listLayers(
        QObject* notebook,
        QVector<Layer>* layers,
        QString* activeId,
        QString* error) {
    if (!layerState().hooksReady) {
        *error = QLatin1String("Layers are not available on this firmware.");
        return false;
    }
    QVector<layers::LayerRecord> records;
    if (!layers_menu::listLayers(
            layerDependencies(), notebook, &records, activeId, error)) {
        return false;
    }
    layers->clear();
    for (int i = 0; i < records.size(); ++i) {
        Layer layer;
        layer.id = records.at(i).id;
        layer.name = records.at(i).name;
        layers->append(layer);
    }
    return true;
}

bool addLayer(QObject* notebook, QString* error) {
    if (!layerState().hooksReady) {
        *error = QLatin1String("Layers are not available on this firmware.");
        return false;
    }
    return layers_menu::addLayerQuietly(layerDependencies(), notebook, error);
}

bool selectLayer(QObject* notebook, QString const& id, QString* error) {
    if (!layerState().hooksReady) {
        *error = QLatin1String("Layers are not available on this firmware.");
        return false;
    }
    return layers_menu::selectLayerQuietly(
        layerDependencies(), notebook, id, error);
}

QString background(QObject* notebook) {
    FirmwareApi& firmware = firmwareApi();
    void* const widget = notebook
        ? notebook_widget::notePadBackgroundWidget(notebook) : nullptr;
    if (!widget || !firmware.backgroundType)
        return QString();
    try {
        return firmware.backgroundType(widget);
    } catch (...) {
        return QString();
    }
}

QString notebookTemplate(QObject* notebook) {
    return notebook_templates::effectiveNotebookTemplate(
        pluginState().notebookTemplates, firmwareApi(), notebook);
}

QString cleanBaseTemplate(QObject* notebook) {
    return notebook_templates::cleanBaseTemplate(
        pluginState().notebookTemplates, firmwareApi(), notebook);
}

bool notebookTemplateHooksReady() {
    return pluginState().notebookTemplates.hooksReady;
}

QStringList backgroundIds() {
    FirmwareApi& firmware = firmwareApi();
    return firmware.rendererMap
        ? QStringList(firmware.rendererMap->keys()) : QStringList();
}

bool installImage(
        QString const& sourcePath,
        QString const& id,
        QString const& baseBackgroundId,
        QString const& fit,
        QRect const& box,
        QString const& blend,
        QString* error) {
    FirmwareApi& firmware = firmwareApi();
    if (!firmware.rendererMap) {
        *error = QLatin1String("Page papers are not available on this firmware.");
        return false;
    }
    try {
        return templates::installAgentImage(
            *firmware.rendererMap, sourcePath, id, baseBackgroundId,
            fit, box, blend, error);
    } catch (...) {
        *error = QLatin1String("The image could not be converted.");
        return false;
    }
}

bool setBackground(
        QObject* notebook,
        QString const& id,
        bool propagate,
        QString* error) {
    FirmwareApi& firmware = firmwareApi();
    if (!firmware.rendererMap || !firmware.setBackgroundTypeOriginal
            || !firmware.widgetSave || !firmware.backgroundType) {
        *error = QLatin1String("Page papers are not available on this firmware.");
        return false;
    }
    // "None" is the stock id of a blank page; it has no renderer entry.
    if (id != QLatin1String("None") && !firmware.rendererMap->contains(id)) {
        *error = QLatin1String("unknown paper id");
        return false;
    }
    // Capture the notebook's current template BEFORE mutating the showing
    // page when `propagate` is false, so new pages created later do not
    // inherit a one-page override or image.
    if (!propagate) {
        notebook_templates::captureInitialTemplateIfUnset(
            pluginState().notebookTemplates, firmware, notebook);
    }
    try {
        // The stock call the paper picker ends in: it stores the id in the
        // page's metadata. Saved at once, like the cover editor. The stock
        // call alone leaves the old paper on screen until the page is next
        // drawn (seen on the device), so ask for that redraw.
        firmware.setBackgroundTypeOriginal(notebook, id);
        firmware.widgetSave(notebook);
        if (firmware.widgetRefresh)
            firmware.widgetRefresh(notebook);
        if (QWidget* const widget = qobject_cast<QWidget*>(notebook))
            widget->update();
    } catch (...) {
        *error = QLatin1String("The notebook refused the paper.");
        return false;
    }
    if (background(notebook) != id) {
        *error = QLatin1String("The notebook did not take the paper.");
        return false;
    }
    if (propagate && firmware.widgetFilePath) {
        try {
            notebook_templates::rememberNotebookTemplate(
                pluginState().notebookTemplates,
                firmware.widgetFilePath(notebook),
                id);
        } catch (...) {
        }
    }
    return true;
}

bool save(QObject* notebook, QString* error) {
    FirmwareApi& firmware = firmwareApi();
    if (!notebook || !firmware.widgetSave) {
        *error = QLatin1String("Saving is not available.");
        return false;
    }
    try {
        firmware.widgetSave(notebook);
    } catch (...) {
        *error = QLatin1String("The notebook did not save.");
        return false;
    }
    // The stock save reports nothing. A failed one leaves the notebook as
    // "<name>.nebo~" with no "<name>.nebo".
    try {
        if (firmware.widgetFilePath
                && !QFileInfo(firmware.widgetFilePath(notebook)).isFile()) {
            *error = QLatin1String(
                "The notebook file is missing after the save.");
            return false;
        }
    } catch (...) {
    }
    return true;
}

bool duplicatePage(QObject* notebook, QString* error) {
    if (!pluginState().pages.hooksReady) {
        *error = QLatin1String("Page operations are not available.");
        return false;
    }
    try {
        return pages::duplicateCurrentPage(
            firmwareApi(), coverState(), notebook, maximumNotebookPages(),
            pageBackupRoot(), error);
    } catch (...) {
        *error = QLatin1String("Page not duplicated: notebook engine error.");
        return false;
    }
}

bool movePage(QObject* notebook, int targetIndex, QString* error) {
    if (!pluginState().pages.hooksReady) {
        *error = QLatin1String("Page operations are not available.");
        return false;
    }
    try {
        return pages::reorderCurrentPage(
            firmwareApi(), coverState(), notebook, targetIndex,
            maximumNotebookPages(), pageBackupRoot(), error);
    } catch (...) {
        *error = QLatin1String("Page not moved: notebook engine error.");
        return false;
    }
}

bool deleteActiveLayer(QObject* notebook, QString* error) {
    if (!layerState().hooksReady) {
        *error = QLatin1String("Layers are not available on this firmware.");
        return false;
    }
    return layers_menu::deleteActiveLayerQuietly(
        layerDependencies(), notebook, error);
}

bool renameLayer(
        QObject* notebook,
        QString const& id,
        QString const& name,
        QString* error) {
    if (!layerState().hooksReady) {
        *error = QLatin1String("Layers are not available on this firmware.");
        return false;
    }
    return layers_menu::renameLayerQuietly(
        layerDependencies(), notebook, id, name, error);
}

} // namespace

Services pluginServices() {
    Services const services = {
        pageInfo, listLayers, addLayer, selectLayer,
        background, notebookTemplate, cleanBaseTemplate,
        notebookTemplateHooksReady, backgroundIds, installImage, setBackground,
        save, duplicatePage, movePage, deleteActiveLayer, renameLayer};
    return services;
}

} // namespace agent_bridge
} // namespace cnt
