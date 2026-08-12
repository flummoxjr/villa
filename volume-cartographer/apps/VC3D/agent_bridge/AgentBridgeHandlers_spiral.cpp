#include "agent_bridge/AgentBridgeServer.hpp"

#include "CWindow.hpp"
#include "SpiralController.hpp"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QRegularExpression>

namespace {
QJsonObject paramsObject(const QJsonValue& params)
{
    return params.isObject() ? params.toObject() : QJsonObject{};
}

QJsonObject launched(SpiralController* controller, const QString& operationId)
{
    QJsonObject result = controller->operation(operationId);
    if (result.isEmpty()) result[QStringLiteral("operationId")] = operationId;
    return result;
}

bool hasRunningKind(SpiralController* controller, const QString& kind)
{
    for (const QJsonValue& value : controller->operations()) {
        const QJsonObject operation = value.toObject();
        if (operation.value(QStringLiteral("kind")).toString() == kind
            && operation.value(QStringLiteral("state")).toString()
                == QLatin1String("running"))
            return true;
    }
    return false;
}

void requireReady(SpiralController* controller)
{
    if (!controller->isReady())
        throw AgentBridgeError{-32005, QStringLiteral("Spiral service is not connected"),
                               {{QStringLiteral("connectionState"),
                                 controller->status().value(QStringLiteral("connectionState"))}}};
}

void requireIdleKind(SpiralController* controller, const QString& kind)
{
    if (hasRunningKind(controller, kind))
        throw AgentBridgeError{-32004, QStringLiteral("A Spiral operation of this kind is already running"),
                               {{QStringLiteral("kind"), kind}}};
}

void requireClientTransferIdle(SpiralController* controller)
{
    if (controller->hasActiveClientTransferOperation()) {
        throw AgentBridgeError{
            -32004,
            QStringLiteral("Another Spiral client transfer is already active"),
            {}};
    }
}

bool safeInputId(const QString& value)
{
    static const QRegularExpression pattern(
        QStringLiteral("^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$"));
    return pattern.match(value).hasMatch();
}

QString hostPathIdentity(QString path)
{
#ifdef Q_OS_MACOS
    if (path == QLatin1String("/var")) path = QStringLiteral("/private/var");
    else if (path.startsWith(QStringLiteral("/var/")))
        path.prepend(QStringLiteral("/private"));
#endif
    return QDir::cleanPath(path);
}
} // namespace

SpiralController* AgentBridgeServer::spiralController() const
{
    if (!_window || !_window->_spiralController)
        throw AgentBridgeError{-32005, QStringLiteral("Spiral controller is unavailable"), {}};
    return _window->_spiralController.get();
}

QJsonObject AgentBridgeServer::handleSpiralStatus(const QJsonValue&)
{
    return spiralController()->status();
}

QJsonObject AgentBridgeServer::handleSpiralProfiles(const QJsonValue&)
{
    return spiralController()->profiles();
}

QJsonObject AgentBridgeServer::handleSpiralConnect(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    QString error;
    int code = -32602;
    const QString id = controller->connectFromRequest(paramsObject(params), &error, &code);
    if (id.isEmpty()) throw AgentBridgeError{code, error, {}};
    return launched(controller, id);
}

QJsonObject AgentBridgeServer::handleSpiralDisconnect(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    QString error;
    int code = -32010;
    const QString id = controller->disconnectFromRequest(
        paramsObject(params).value(QStringLiteral("force")).toBool(false), &error, &code);
    if (id.isEmpty()) throw AgentBridgeError{code, error, {}};
    return launched(controller, id);
}

QJsonObject AgentBridgeServer::handleSpiralReconnect(const QJsonValue&)
{
    SpiralController* controller = spiralController();
    QString error;
    int code = -32005;
    const QString id = controller->reconnectFromRequest(&error, &code);
    if (id.isEmpty()) throw AgentBridgeError{code, error, {}};
    return launched(controller, id);
}

QJsonObject AgentBridgeServer::handleSpiralConfiguration(const QJsonValue&)
{
    return spiralController()->configuration();
}

QJsonObject AgentBridgeServer::handleSpiralDataset(const QJsonValue&)
{
    return spiralController()->dataset();
}

QJsonObject AgentBridgeServer::handleSpiralEvents(const QJsonValue& params)
{
    const QJsonObject object = paramsObject(params);
    return spiralController()->events(
        object.value(QStringLiteral("cursor")).toInteger(0),
        object.value(QStringLiteral("limit")).toInt(100));
}

QJsonObject AgentBridgeServer::handleSpiralOperationStatus(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    const QString id = paramsObject(params).value(QStringLiteral("operationId")).toString();
    const QJsonObject operation = controller->operation(id);
    if (operation.isEmpty())
        throw AgentBridgeError{-32007, QStringLiteral("Unknown Spiral operation"),
                               {{QStringLiteral("operationId"), id}}};
    return operation;
}

QJsonObject AgentBridgeServer::handleSpiralOperationCancel(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    const QString id = paramsObject(params).value(QStringLiteral("operationId")).toString();
    QString error;
    int code = -32010;
    if (!controller->cancelOperation(id, &error, &code))
        throw AgentBridgeError{code, error,
                               {{QStringLiteral("operationId"), id}}};
    return controller->operation(id);
}

QJsonObject AgentBridgeServer::handleSpiralRebuild(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("rebuild"));
    requireClientTransferIdle(controller);
    const QJsonObject object = paramsObject(params);
    if (!object.value(QStringLiteral("confirm")).toBool())
        throw AgentBridgeError{-32602, QStringLiteral("rebuild requires confirm=true"), {}};
    const bool defaultsPresent = object.contains(QStringLiteral("defaults"));
    const bool defaults = object.value(QStringLiteral("defaults")).toBool();
    const bool requestPresent = object.contains(QStringLiteral("request"));
    if ((defaultsPresent && defaults) == requestPresent)
        throw AgentBridgeError{-32602,
            QStringLiteral("Specify exactly one of defaults=true or request"), {}};
    if (defaultsPresent && !defaults)
        throw AgentBridgeError{-32602, QStringLiteral("defaults must be true when supplied"), {}};
    const QString id = defaults
        ? controller->rebuildWithDefaults()
        : controller->rebuildOpaque(object.value(QStringLiteral("request")).toObject());
    return launched(controller, id);
}

QJsonObject AgentBridgeServer::handleSpiralRun(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("run"));
    const QJsonObject object = paramsObject(params);
    const QString id = controller->runIterations(
        object.value(QStringLiteral("iterations")).toInt(),
        object.value(QStringLiteral("influenceConfig")).toObject(),
        object.value(QStringLiteral("runConfig")).toObject(),
        object.value(QStringLiteral("inputs")).toObject());
    return launched(controller, id);
}

QJsonObject AgentBridgeServer::handleSpiralStop(const QJsonValue&)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    const QString sessionState = controller->status().value(QStringLiteral("session"))
                                     .toObject().value(QStringLiteral("state")).toString();
    if (sessionState != QLatin1String("Running")
        && !hasRunningKind(controller, QStringLiteral("run")))
        throw AgentBridgeError{-32004, QStringLiteral("The Spiral session is not running"), {}};
    requireIdleKind(controller, QStringLiteral("stop"));
    return launched(controller, controller->stopAfterIteration());
}

QJsonObject AgentBridgeServer::handleSpiralPreviewExport(const QJsonValue&)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("preview_export"));
    requireClientTransferIdle(controller);
    return launched(controller, controller->requestPreview());
}

QJsonObject AgentBridgeServer::handleSpiralCheckpointSave(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("checkpoint_save"));
    const QString name = paramsObject(params).value(QStringLiteral("name")).toString();
    if (!safeInputId(name))
        throw AgentBridgeError{-32602, QStringLiteral("Checkpoint name is not a safe identifier"), {}};
    return launched(controller, controller->saveCheckpoint(name));
}

QJsonObject AgentBridgeServer::handleSpiralCheckpointDownload(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("checkpoint_download"));
    requireClientTransferIdle(controller);
    const QString path = paramsObject(params).value(QStringLiteral("localPath")).toString();
    const QFileInfo info(path);
    if (!info.isAbsolute() || !QFileInfo(info.absolutePath()).isDir())
        throw AgentBridgeError{-32007,
            QStringLiteral("localPath must be absolute and its parent directory must exist"), {}};
    return launched(controller, controller->downloadCheckpoint(info.absoluteFilePath()));
}

QJsonObject AgentBridgeServer::handleSpiralCheckpointLoad(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("checkpoint_load"));
    requireClientTransferIdle(controller);
    const QJsonObject object = paramsObject(params);
    const QString hostPath = object.value(QStringLiteral("hostPath")).toString();
    const QString localPath = object.value(QStringLiteral("localPath")).toString();
    if (hostPath.isEmpty() == localPath.isEmpty())
        throw AgentBridgeError{-32602,
            QStringLiteral("Specify exactly one of hostPath or localPath"), {}};
    if (!hostPath.isEmpty()) {
        const QString wanted = hostPathIdentity(hostPath);
        bool advertised = false;
        for (const QString& candidate : controller->serviceCheckpoints())
            if (hostPathIdentity(candidate) == wanted) advertised = true;
        if (!advertised)
            throw AgentBridgeError{-32007,
                QStringLiteral("hostPath was not advertised by the Spiral service"), {}};
    } else if (!QFileInfo(localPath).isFile()) {
        throw AgentBridgeError{-32007, QStringLiteral("localPath does not name an existing file"), {}};
    }
    return launched(controller, controller->loadCheckpoint(
        hostPath, localPath,
        object.value(QStringLiteral("allowRebuild")).toBool(false)));
}

QJsonObject AgentBridgeServer::handleSpiralInputUpload(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    const QJsonObject object = paramsObject(params);
    const QString kind = object.value(QStringLiteral("kind")).toString();
    const QString path = object.value(QStringLiteral("localPath")).toString();
    const QString inputId = object.value(QStringLiteral("inputId")).toString();
    const QString role = object.value(QStringLiteral("role")).toString();
    if (!safeInputId(inputId))
        throw AgentBridgeError{-32602, QStringLiteral("inputId is not a safe identifier"), {}};
    if (kind != QLatin1String("pcl") && object.contains(QStringLiteral("role")))
        throw AgentBridgeError{-32602, QStringLiteral("role is valid only for PCL input"), {}};
    const QFileInfo info(path);
    if ((kind == QLatin1String("patch") && !info.isDir())
        || (kind != QLatin1String("patch") && !info.isFile()))
        throw AgentBridgeError{-32007,
            kind == QLatin1String("patch")
                ? QStringLiteral("Patch localPath must be an existing directory")
                : QStringLiteral("Input localPath must be an existing file"), {}};
    if (hasRunningKind(controller, QStringLiteral("input_upload")))
        throw AgentBridgeError{-32004, QStringLiteral("A Spiral input upload is already running"), {}};
    requireClientTransferIdle(controller);
    const QString id = kind == QLatin1String("patch")
        ? controller->uploadPatch(info.absoluteFilePath(), inputId)
        : controller->uploadJsonInput(kind, info.absoluteFilePath(), inputId, role);
    return launched(controller, id);
}

QJsonObject AgentBridgeServer::handleSpiralInputRemove(const QJsonValue& params)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    const QJsonObject object = paramsObject(params);
    const QString inputId = object.value(QStringLiteral("inputId")).toString();
    if (!safeInputId(inputId))
        throw AgentBridgeError{-32602, QStringLiteral("inputId is not a safe identifier"), {}};
    return launched(controller, controller->removeEphemeralInput(
        object.value(QStringLiteral("kind")).toString(), inputId));
}

QJsonObject AgentBridgeServer::handleSpiralInputsCommit(const QJsonValue&)
{
    SpiralController* controller = spiralController();
    requireReady(controller);
    requireIdleKind(controller, QStringLiteral("inputs_commit"));
    return launched(controller, controller->commitInputs());
}
