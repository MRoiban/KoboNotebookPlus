#pragma once

#include <QPointer>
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
    // The showing page's paper id ("" when unknown), and every id that can
    // be set (built-in papers, custom templates, agent backgrounds).
    QString (*background)(QObject* notebook);
    QStringList (*backgroundIds)();
    // Converts an uploaded image and registers it under `id` (see
    // templates::installAgentBackground). Does not change any page.
    bool (*installBackground)(
        QString const& sourcePath,
        QString const& id,
        QString const& fit,
        QString* error);
    // Sets the showing page's paper to a registered id and saves.
    bool (*setBackground)(QObject* notebook, QString const& id, QString* error);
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
