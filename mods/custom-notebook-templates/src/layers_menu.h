#pragma once

#include "layers_preview.h"

#include <cstddef>
#include <cstdint>
#include <type_traits>

class QObject;

namespace cnt {
namespace layers_menu {

// Firmware-private object sizes and base offsets used only while constructing
// the native layer popup. The umbrella supplies the values verified for the
// pinned firmware; this aggregate itself has no initialization side effects.
struct Pins {
    size_t nickelTouchMenuBytes;
    size_t toolRowBytes;
    uintptr_t rowGestureReceiverOffset;
    uintptr_t controllerViewOffset;
};

// Copied into Qt signal functors. Every pointer in preview refers to
// process-lifetime PluginState and Pins contains only scalar firmware facts.
struct Dependencies {
    layers_preview::Dependencies preview;
    Pins pins;
};
static_assert(std::is_pod<Pins>::value,
    "layer menu pins must remain inert POD data");
static_assert(std::is_pod<Dependencies>::value,
    "layer menu dependencies must remain copyable POD data");

void showPopup(Dependencies dependencies, QObject* controller);

// The popup's operations for a caller with nobody at the screen (the agent
// bridge). Failures come back in `error`; nothing is shown on the Kobo.
// `controller` may be the notebook widget itself. Layers are listed bottom
// to top, the page's own layer ("Layer 1") first. The quiet delete skips the
// on-screen question, so its caller must have the user's go-ahead already
// (the agent bridge requires `"confirm": true`); the notebook backup is still
// made first.
bool listLayers(
    Dependencies dependencies,
    QObject* controller,
    QVector<layers::LayerRecord>* layers,
    QString* activeId,
    QString* error);
bool addLayerQuietly(
    Dependencies dependencies,
    QObject* controller,
    QString* error);
bool selectLayerQuietly(
    Dependencies dependencies,
    QObject* controller,
    QString const& id,
    QString* error);

bool deleteActiveLayerQuietly(
    Dependencies dependencies,
    QObject* controller,
    QString* error);
// Renames an added layer in the plugin's own layer record. No ink changes.
bool renameLayerQuietly(
    Dependencies dependencies,
    QObject* controller,
    QString const& id,
    QString const& name,
    QString* error);

} // namespace layers_menu
} // namespace cnt
