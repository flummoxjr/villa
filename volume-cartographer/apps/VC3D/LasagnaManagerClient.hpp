#pragma once

#include <functional>

#include <QJsonObject>
#include <QString>

class QObject;

// One-shot, asynchronous adapter for las_manager's versioned machine mode.
// The Python manager remains the durable authority; VC3D never parses its
// human tables or mirrors external runs into the bridge job registry.
class LasagnaManagerClient final
{
public:
    struct Result {
        bool ok{false};
        QJsonObject data;
        QString errorKind;
        QString errorMessage;
        QJsonObject errorDetails;
    };

    using Callback = std::function<void(Result)>;

    static void invoke(
        QObject* owner,
        const QString& action,
        const QJsonObject& request,
        int timeoutMs,
        Callback callback);

    static QString executable();
};
