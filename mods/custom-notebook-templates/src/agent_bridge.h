#pragma once

#include <QPointer>
#include <QRect>
#include <QString>
#include <QStringList>
#include <QVector>

class QObject;
struct FirmwareApi;

namespace cnt {
namespace notebook_gestures {
struct RuntimeState;
}

// Agent bridge: lets a program on the dev machine (kobo-touch, over SSH) put
// ink on the open notebook page and switch notebook tools.
//
// Transport is a request directory on tmpfs (never the FAT partition): a
// client renames `<id>.json` into /tmp/knp-agent/in and reads the reply from
// /tmp/knp-agent/out/<id>.json. See notes/AGENT_INK.md for the protocol.
// Two requests do write to the FAT partition, through the plugin's existing
// code: `background` (a page picture, then a notebook save) and `layer add`
// (a notebook save and backup).
//
// Ink goes in through the stock pen path: ordinary QTouchEvents whose touch
// point carries the Pen flag, sent to the notebook widget, which is exactly
// what Nickel delivers for the real stylus. MyScript is only read (stroke
// count, idle state); pages and layers go through the plugin's own code.
namespace agent_bridge {

struct RuntimeState {
    QPointer<QObject> bridge;
};

struct Layer {
    QString id;
    QString name;
};

// What the bridge needs from the rest of the plugin, as plain functions so
// the bridge does not depend on the hook translation units. Any entry may be
// null; the matching request then answers `unavailable`.
struct Services {
    // Zero-based index of the page that is showing, and the page count.
    bool (*pageInfo)(QObject* notebook, int* index, int* count);
    // Layers of the showing page, bottom to top, and the active one's id.
    bool (*listLayers)(
        QObject* notebook,
        QVector<Layer>* layers,
        QString* activeId,
        QString* error);
    // Adds a layer on top and makes it active (saves a notebook backup).
    bool (*addLayer)(QObject* notebook, QString* error);
    bool (*selectLayer)(QObject* notebook, QString const& id, QString* error);
    // The showing page's paper id ("" when unknown), the notebook's defined
    // template for newly created pages, the clean (non-image) base template,
    // whether new-page inheritance hooks are active, and every registered id.
    QString (*background)(QObject* notebook);
    QString (*notebookTemplate)(QObject* notebook);
    QString (*cleanBaseTemplate)(QObject* notebook);
    bool (*notebookTemplateHooksReady)();
    QStringList (*backgroundIds)();
    // Composites an uploaded image over `baseBackgroundId` inside `box` and
    // registers it under `id` (see templates::installAgentImage).
    bool (*installImage)(
        QString const& sourcePath,
        QString const& id,
        QString const& baseBackgroundId,
        QString const& fit,
        QRect const& box,
        QString const& blend,
        QString* error);
    // Sets the showing page's paper to a registered id and saves. When
    // `propagate` is true, updates the notebook's defined template for new
    // pages; when false, preserves the existing defined template.
    bool (*setBackground)(
        QObject* notebook,
        QString const& id,
        bool propagate,
        QString* error);
    // Writes the open notebook to its file now (the stock save).
    bool (*save)(QObject* notebook, QString* error);
    // The plugin's own page operations: a notebook backup, then the change.
    bool (*duplicatePage)(QObject* notebook, QString* error);
    bool (*movePage)(QObject* notebook, int targetIndex, QString* error);
    // Deletes the active added layer and its ink, after a notebook backup.
    bool (*deleteActiveLayer)(QObject* notebook, QString* error);
    bool (*renameLayer)(
        QObject* notebook,
        QString const& id,
        QString const& name,
        QString* error);
};

// Idempotent. Never throws; a failure only leaves the bridge unavailable.
void start(
    FirmwareApi& api,
    notebook_gestures::RuntimeState& notebooks,
    RuntimeState& state,
    void* iinknoteHandle,
    Services const& services);

// The services backed by this plugin's page and layer code.
Services pluginServices();

} // namespace agent_bridge
} // namespace cnt
