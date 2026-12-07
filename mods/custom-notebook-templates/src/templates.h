#pragma once

#include <QMap>
#include <QRect>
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
// Composites `sourcePath` (PNG or JPEG) over `baseBackgroundId` inside `box`
// on the 1404 x 1872 page, converts it to a paper overlay, and registers it
// under `id`. `fit` is contain, cover or stretch; `blend` is over or multiply.
bool installAgentImage(
    QMap<QString, QString>& rendererMap,
    QString const& sourcePath,
    QString const& id,
    QString const& baseBackgroundId,
    QString const& fit,
    QRect const& box,
    QString const& blend,
    QString* error);

} // namespace templates
} // namespace cnt
