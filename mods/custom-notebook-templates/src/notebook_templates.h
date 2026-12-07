#pragma once

#include "abi_types.h"

#include <QMap>
#include <QString>

class QObject;
struct FirmwareApi;

namespace cnt {
namespace notebook_templates {

// Per-notebook defined template tracking and new-page inheritance hooks.
//
// Stock Nickel copies `kobo.backgroundType` from the last page onto each
// newly appended page inside `IInkNotePadWidget::onContentChanged`. That means
// adding a one-off image to the last page causes the next page to inherit the
// image instead of the notebook's template.
//
// This module separates a notebook's defined template from per-page images:
//   - Picking a template in "Change page background" (or setting a template
//     through the agent bridge) records that template for the notebook.
//   - Adding an image does NOT change the notebook's defined template unless
//     explicitly requested (`propagate = true`).
//   - When Nickel appends a new page in `onContentChanged`, the hook rewrites
//     the new page's `kobo.backgroundType` to the notebook's defined template.
struct RuntimeState {
    bool hooksReady = false;
    bool loaded = false;
    QMap<QString, QString> templatesByNotebook;

    OnContentChanged onContentChangedOriginal = nullptr;
    PartGetMetadata partGetMetadata = nullptr;
    PartSetMetadata partSetMetadata = nullptr;
    ParameterSetGetString parameterSetGetString = nullptr;
    ParameterSetSetString parameterSetSetString = nullptr;
};

// Installs the pinned `setBackgroundType` and `onContentChanged` hooks.
// Fails closed on any symbol/VMA mismatch so stock behavior stays intact.
bool installHooks(void* iinknoteHandle);

// Returns the explicitly recorded defined template for `notebookPath`, or ""
// if none has been recorded yet.
QString savedNotebookTemplate(RuntimeState& state, QString const& notebookPath);

// Persists `templateId` as the defined template for `notebookPath`.
bool rememberNotebookTemplate(
    RuntimeState& state,
    QString const& notebookPath,
    QString const& templateId);

// Returns the effective template for new pages of `notebook`: the saved
// notebook template if valid, otherwise the showing page's non-image template,
// otherwise the nearest earlier non-image page's template, otherwise "None".
QString effectiveNotebookTemplate(
    RuntimeState& state,
    FirmwareApi& firmware,
    QObject* notebook);

// Like `effectiveNotebookTemplate`, but always returns a non-image template
// (used when restoring a page to clean paper or replacing an image).
QString cleanBaseTemplate(
    RuntimeState& state,
    FirmwareApi& firmware,
    QObject* notebook);

// If no defined template is recorded yet for `notebook`, captures the current
// clean template before a per-page override (such as `add_image`) replaces the
// showing page's background.
QString captureInitialTemplateIfUnset(
    RuntimeState& state,
    FirmwareApi& firmware,
    QObject* notebook);

} // namespace notebook_templates
} // namespace cnt
