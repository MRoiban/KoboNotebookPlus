#pragma once

#include <QMap>
#include <QString>
#include <QVector>

#include <cstdint>

namespace cnt {
namespace templates {

struct CustomTemplate {
    QString id;
    QString label;
    QString icon;
    QString backgroundBase;
};

struct TemplateRuntimeState {
    QVector<CustomTemplate> customTemplates;
};

bool locateRendererMap(
    void* backgroundOptionsOriginal,
    QMap<QString, QString>*& rendererMap,
    uintptr_t& iinknoteBase);
bool loadManifest(
    QMap<QString, QString>& rendererMap,
    TemplateRuntimeState& state);
void loadAutomaticTemplates(
    QMap<QString, QString>& rendererMap,
    TemplateRuntimeState& state);

// Page backgrounds installed at run time by the agent bridge. They live in
// their own folder, never appear in the paper picker, and are named by an id
// the client derives from the image's content ("Agent_" + 12 hex digits), so
// the same picture is stored once however many pages use it.
bool agentBackgroundId(QString const& id);
// Registers every background already in the folder (called once at startup,
// so pages keep their picture across restarts). Returns how many.
int loadAgentBackgrounds(QMap<QString, QString>& rendererMap);
// Converts `sourcePath` (any image Qt reads; PNG and JPEG) to a page-sized
// paper and registers it under `id`. `fit` is contain, cover or stretch.
bool installAgentBackground(
    QMap<QString, QString>& rendererMap,
    QString const& sourcePath,
    QString const& id,
    QString const& fit,
    QString* error);

} // namespace templates
} // namespace cnt
