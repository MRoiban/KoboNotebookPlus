#pragma once

#include "agent_bridge.h"

#include <QJsonObject>
#include <QPoint>
#include <QString>

class QWidget;
struct FirmwareApi;

namespace cnt {
namespace agent_selection {

struct Capabilities {
    bool selection;
    bool transform;
    bool erase;
    bool copyPaste;
    bool duplicate;
    bool style;
    bool convert;

    Capabilities()
        : selection(false),
          transform(false),
          erase(false),
          copyPaste(false),
          duplicate(false),
          style(false),
          convert(false) {}
};

// Direct MyScript selection and editing backend for the agent bridge.
// Resolves all additional libiink.so symbols against pinned ELF VMAs at
// initialization and fails closed if any symbol does not match.
class Engine {
public:
    Engine();
    ~Engine();

    void resolve(FirmwareApi const& api, void* iinkHandle);

    Capabilities capabilities() const;

    // Executes a `"selection"` bridge request on the open, idle notebook.
    // Returns true on success (filling `response`), or false (setting
    // `errorCode` and optional `errorDetail`).
    bool execute(
        FirmwareApi& api,
        agent_bridge::Services const& services,
        QWidget* notebook,
        QPoint const& pageOrigin,
        QJsonObject const& request,
        QJsonObject* response,
        QString* errorCode,
        QString* errorDetail) const;

private:
    struct Impl;
    Impl* impl_;

    Engine(Engine const&);
    Engine& operator=(Engine const&);
};

} // namespace agent_selection
} // namespace cnt
