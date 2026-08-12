#include "SpiralController.hpp"

#include "SpiralSshTunnel.hpp"
#include "VCSettings.hpp"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSettings>
#include <QUrl>
#include <QUuid>

#include <algorithm>

namespace {
constexpr qsizetype kMaximumEventBytes = 8 * 1024 * 1024;
constexpr qsizetype kMaximumEvents = 1024;
constexpr qsizetype kMaximumCompletedOperations = 128;

bool isTerminal(const QJsonObject& operation)
{
    const QString state = operation.value(QStringLiteral("state")).toString();
    return state == QLatin1String("succeeded")
        || state == QLatin1String("failed")
        || state == QLatin1String("cancelled");
}

} // namespace

SpiralController::SpiralController(QObject* parent) : QObject(parent)
{
    _manager = new SpiralServiceManager(this);

    connect(_manager, &SpiralServiceManager::connectionStateChanged,
            this, &SpiralController::handleConnectionState);
    connect(_manager, &SpiralServiceManager::serviceStateChanged,
            this, &SpiralController::serviceStateChanged);
    connect(_manager, &SpiralServiceManager::datasetResolved, this,
            [this](const QJsonObject& value) {
                _dataset = value;
                emit datasetResolved(value);
            });
    connect(_manager, &SpiralServiceManager::configurationCatalogChanged, this,
            [this](const QJsonObject& value) {
                _configuration = value;
                emit configurationCatalogChanged(value);
            });
    connect(_manager, &SpiralServiceManager::configurationReviewRequested,
            this, &SpiralController::configurationReviewRequested);
    connect(_manager, &SpiralServiceManager::sessionSynchronized,
            this, &SpiralController::sessionSynchronized);
    connect(_manager, &SpiralServiceManager::sessionStatusChanged,
            this, &SpiralController::handleSessionStatus);
    connect(_manager, &SpiralServiceManager::sessionActiveChanged,
            this, &SpiralController::sessionActiveChanged);
    connect(_manager, &SpiralServiceManager::previewAvailable, this,
            [this](const QString& path, qint64 generation) {
                _lastPreviewPath = path;
                _lastPreviewGeneration = generation;
                const QString operationId = takeRunning(QStringLiteral("preview_export"));
                if (!operationId.isEmpty()) {
                    finishOperation(operationId, QStringLiteral("succeeded"),
                                    {{QStringLiteral("manifestPath"), path},
                                     {QStringLiteral("generation"), generation}});
                }
                emit previewAvailable(path, generation);
            });
    connect(_manager, &SpiralServiceManager::previewTransferProgress,
            this, &SpiralController::previewTransferProgress);
    connect(_manager, &SpiralServiceManager::checkpointDownloadProgress, this,
            [this](const QString& phase, qint64 received, qint64 total) {
                const QString operationId = firstRunning(QStringLiteral("checkpoint_download"));
                if (!operationId.isEmpty()) {
                    setOperationProgress(operationId,
                        {{QStringLiteral("phase"), phase},
                         {QStringLiteral("bytesReceived"), received},
                         {QStringLiteral("totalBytes"), total}});
                }
                emit checkpointDownloadProgress(phase, received, total);
            });
    connect(_manager, &SpiralServiceManager::checkpointDownloadFinished, this,
            [this](const QString& path, const QString& error) {
                const QString operationId = takeRunning(QStringLiteral("checkpoint_download"));
                if (!operationId.isEmpty())
                    finishOperation(operationId,
                                    error.isEmpty() ? QStringLiteral("succeeded")
                                                    : QStringLiteral("failed"),
                                    {{QStringLiteral("localPath"), path}}, error);
                emit checkpointDownloadFinished(path, error);
            });
    connect(_manager, &SpiralServiceManager::checkpointUploadProgress,
            this, &SpiralController::checkpointUploadProgress);
    connect(_manager, &SpiralServiceManager::checkpointLoaded, this,
            [this](const QString& path, qint64 iteration) {
                const QString operationId = takeRunning(QStringLiteral("checkpoint_load"));
                if (!operationId.isEmpty())
                    finishOperation(operationId, QStringLiteral("succeeded"),
                                    {{QStringLiteral("hostPath"), path},
                                     {QStringLiteral("restoredIteration"), iteration}});
                emit checkpointLoaded(path, iteration);
            });
    connect(_manager, &SpiralServiceManager::checkpointLoadRefused, this,
            [this](const QString& hostPath, const QString& localPath,
                   const QStringList& reasons, const QString& stage,
                   const QString& message) {
                const QString operationId = takeRunning(QStringLiteral("checkpoint_load"));
                if (!operationId.isEmpty()) {
                    QJsonArray reasonArray;
                    for (const QString& reason : reasons) reasonArray.append(reason);
                    finishOperation(operationId, QStringLiteral("failed"),
                        {{QStringLiteral("hostPath"), hostPath},
                         {QStringLiteral("localPath"), localPath},
                         {QStringLiteral("reasons"), reasonArray},
                         {QStringLiteral("rebuildStage"), stage}}, message);
                }
                emit checkpointLoadRefused(hostPath, localPath, reasons, stage, message);
            });
    connect(_manager, &SpiralServiceManager::inputUploadFinished, this,
            [this](const QString& inputId, const QString& error) {
                const QString operationId = _uploadOperationByInput.take(inputId);
                if (!operationId.isEmpty())
                    finishOperation(operationId,
                                    error.isEmpty() ? QStringLiteral("succeeded")
                                                    : QStringLiteral("failed"),
                                    {{QStringLiteral("inputId"), inputId}}, error);
                emit inputUploadFinished(inputId, error);
            });
    connect(_manager, &SpiralServiceManager::commitInputsFinished, this,
            [this](const QStringList& ids, const QString& error) {
                const QString operationId = takeRunning(QStringLiteral("inputs_commit"));
                QJsonArray committed;
                for (const QString& id : ids) committed.append(id);
                if (!operationId.isEmpty())
                    finishOperation(operationId,
                                    error.isEmpty() ? QStringLiteral("succeeded")
                                                    : QStringLiteral("failed"),
                                    {{QStringLiteral("committedIds"), committed}}, error);
                emit commitInputsFinished(ids, error);
            });
    connect(_manager, &SpiralServiceManager::structuredEvent, this,
            [this](const QJsonObject& serviceEvent) {
                QJsonObject event = sanitized(serviceEvent).toObject();
                const qint64 sequence =
                    event.value(QStringLiteral("sequence")).toInteger();
                if (sequence > 0 && _lastServiceSequence > 0
                    && sequence <= _lastServiceSequence)
                    event[QStringLiteral("serviceSequenceReset")] = true;
                _lastServiceSequence = sequence;
                event[QStringLiteral("serviceSequence")] = _lastServiceSequence;
                event[QStringLiteral("connectionEpoch")] = qint64(_connectionEpoch);
                appendEvent(event);
            });
    connect(_manager, &SpiralServiceManager::eventStreamStatus, this,
            [this](const QJsonObject& status) {
                _lastServiceDropped = status.value(QStringLiteral("dropped")).toInteger();
                _lastServiceCursorReset = status.value(QStringLiteral("cursor_reset")).toBool();
            });
    connect(_manager, &SpiralServiceManager::commandFinished,
            this, &SpiralController::resolveManagerCommand);
    connect(_manager, &SpiralServiceManager::logMessage,
            this, &SpiralController::logMessage);
    connect(_manager, &SpiralServiceManager::errorOccurred,
            this, &SpiralController::errorOccurred);
}

QString SpiralController::now()
{
    return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
}

QString SpiralController::connectionStateName(ConnectionState state)
{
    switch (state) {
    case ConnectionState::Disconnected: return QStringLiteral("disconnected");
    case ConnectionState::Starting: return QStringLiteral("starting");
    case ConnectionState::Connecting: return QStringLiteral("connecting");
    case ConnectionState::Ready: return QStringLiteral("ready");
    case ConnectionState::Reconnecting: return QStringLiteral("reconnecting");
    case ConnectionState::Failed: return QStringLiteral("failed");
    }
    return QStringLiteral("unknown");
}

QJsonValue SpiralController::sanitized(const QJsonValue& value, const QString& key)
{
    const QString normalized = key.toLower();
    if (normalized.contains(QStringLiteral("authorization"))
        || normalized.contains(QStringLiteral("api_key"))
        || normalized.contains(QStringLiteral("apikey"))
        || normalized.contains(QStringLiteral("credential"))
        || normalized.contains(QStringLiteral("password"))
        || normalized.contains(QStringLiteral("nonce"))
        || normalized.contains(QStringLiteral("secret"))
        || normalized.contains(QStringLiteral("access_token"))
        || normalized.contains(QStringLiteral("refresh_token"))
        || normalized.contains(QStringLiteral("private_key"))
        || normalized.contains(QStringLiteral("privatekey"))
        || normalized.contains(QStringLiteral("bearer"))
        || normalized == QLatin1String("token"))
        return QStringLiteral("<redacted>");
    if (value.isObject()) {
        QJsonObject result;
        const QJsonObject object = value.toObject();
        for (auto it = object.begin(); it != object.end(); ++it)
            result.insert(it.key(), sanitized(it.value(), it.key()));
        return result;
    }
    if (value.isArray()) {
        QJsonArray result;
        for (const QJsonValue& item : value.toArray()) result.append(sanitized(item));
        return result;
    }
    if (value.isString()
        && (normalized.contains(QStringLiteral("url"))
            || normalized.contains(QStringLiteral("endpoint")))) {
        QUrl url(value.toString());
        if (url.isValid() && !url.scheme().isEmpty()) {
            url.setUserInfo({});
            url.setQuery({});
            url.setFragment({});
            return url.toString(QUrl::FullyEncoded);
        }
    }
    return value;
}

QString SpiralController::startOperation(const QString& kind, bool cancellable,
                                         const QJsonObject& request)
{
    const QString operationId = QStringLiteral("spiral-op-")
        + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QJsonObject operation{
        {QStringLiteral("operationId"), operationId},
        {QStringLiteral("kind"), kind},
        {QStringLiteral("state"), QStringLiteral("running")},
        {QStringLiteral("createdAt"), now()},
        {QStringLiteral("startedAt"), now()},
        {QStringLiteral("eventStartCursor"), _nextEventCursor},
        {QStringLiteral("cancellable"), cancellable},
    };
    if (!request.isEmpty()) operation[QStringLiteral("request")] = sanitized(request);
    _operations.insert(operationId, operation);
    _operationOrder.append(operationId);
    _runningByKind[kind].append(operationId);
    emit operationChanged(operation);
    appendSyntheticEvent(QStringLiteral("operation"), QStringLiteral("info"),
                         QStringLiteral("Spiral operation started"),
                         {{QStringLiteral("operationId"), operationId},
                          {QStringLiteral("operationKind"), kind},
                          {QStringLiteral("state"), QStringLiteral("running")}});
    return operationId;
}

bool SpiralController::hasActiveClientTransferOperation() const
{
    for (const QString& kind : {
             QStringLiteral("rebuild"),
             QStringLiteral("preview_export"),
             QStringLiteral("checkpoint_download"),
             QStringLiteral("checkpoint_load"),
             QStringLiteral("input_upload"),
         }) {
        if (!firstRunning(kind).isEmpty()) return true;
    }
    return false;
}

QString SpiralController::startClientTransferOperation(
    const QString& kind, bool cancellable, const QJsonObject& request)
{
    if (!hasActiveClientTransferOperation())
        return startOperation(kind, cancellable, request);
    return {};
}

void SpiralController::finishOperation(const QString& operationId,
                                       const QString& state,
                                       const QJsonObject& result,
                                       const QString& error)
{
    auto it = _operations.find(operationId);
    if (it == _operations.end() || isTerminal(it.value())) return;
    QJsonObject operation = it.value();
    operation[QStringLiteral("state")] = state;
    operation[QStringLiteral("finishedAt")] = now();
    operation[QStringLiteral("cancellable")] = false;
    if (!result.isEmpty()) operation[QStringLiteral("result")] = sanitized(result);
    if (!error.isEmpty()) operation[QStringLiteral("error")] = error;
    it.value() = operation;
    QStringList& ids = _runningByKind[operation.value(QStringLiteral("kind")).toString()];
    ids.removeAll(operationId);
    emit operationChanged(operation);
    appendSyntheticEvent(QStringLiteral("operation"),
                         state == QLatin1String("failed") ? QStringLiteral("error")
                                                          : QStringLiteral("info"),
                         QStringLiteral("Spiral operation %1").arg(state),
                         {{QStringLiteral("operationId"), operationId},
                          {QStringLiteral("operationKind"),
                           operation.value(QStringLiteral("kind"))},
                          {QStringLiteral("state"), state},
                          {QStringLiteral("error"), error}});
    pruneOperations();
}

void SpiralController::setOperationProgress(const QString& operationId,
                                            const QJsonObject& progress)
{
    auto it = _operations.find(operationId);
    if (it == _operations.end() || isTerminal(it.value())) return;
    QJsonObject operation = it.value();
    operation[QStringLiteral("progress")] = sanitized(progress);
    operation[QStringLiteral("updatedAt")] = now();
    it.value() = operation;
    emit operationChanged(operation);
}

QString SpiralController::firstRunning(const QString& kind) const
{
    for (const QString& id : _runningByKind.value(kind)) {
        const auto it = _operations.constFind(id);
        if (it != _operations.constEnd() && !isTerminal(it.value())) return id;
    }
    return {};
}

bool SpiralController::hasRunningConnectionAttempt() const
{
    return !firstRunning(QStringLiteral("connect")).isEmpty()
        || !firstRunning(QStringLiteral("reconnect")).isEmpty();
}

void SpiralController::cancelRunningConnectionAttempts(const QString& reason)
{
    for (const QString& kind : {QStringLiteral("connect"),
                                QStringLiteral("reconnect")}) {
        while (true) {
            const QString id = firstRunning(kind);
            if (id.isEmpty()) break;
            finishOperation(id, QStringLiteral("cancelled"),
                            {{QStringLiteral("reason"), reason}});
        }
    }
}

QString SpiralController::takeRunning(const QString& kind)
{
    return firstRunning(kind);
}

void SpiralController::pruneOperations()
{
    qsizetype completed = 0;
    for (const QString& id : _operationOrder)
        if (_operations.contains(id) && isTerminal(_operations.value(id))) ++completed;
    while (completed > kMaximumCompletedOperations) {
        const QString id = _operationOrder.takeFirst();
        const auto it = _operations.constFind(id);
        if (it == _operations.constEnd()) continue;
        if (!isTerminal(it.value())) {
            _operationOrder.append(id);
            continue;
        }
        _operations.remove(id);
        --completed;
    }
}

void SpiralController::appendEvent(QJsonObject event)
{
    const qint64 cursor = ++_nextEventCursor;
    event[QStringLiteral("cursor")] = cursor;
    if (!event.contains(QStringLiteral("timestamp"))) event[QStringLiteral("timestamp")] = now();
    if (!event.contains(QStringLiteral("connectionEpoch")))
        event[QStringLiteral("connectionEpoch")] = qint64(_connectionEpoch);
    const qsizetype bytes = QJsonDocument(event).toJson(QJsonDocument::Compact).size();
    _events.push_back(EventRecord{cursor, bytes, event});
    _eventBytes += bytes;
    while (!_events.empty()
           && (static_cast<qsizetype>(_events.size()) > kMaximumEvents
               || _eventBytes > kMaximumEventBytes)) {
        _eventBytes -= _events.front().bytes;
        _events.pop_front();
    }
    emit structuredEvent(event);
}

void SpiralController::appendSyntheticEvent(const QString& kind,
                                            const QString& severity,
                                            const QString& text,
                                            const QJsonObject& payload)
{
    appendEvent({{QStringLiteral("kind"), kind},
                 {QStringLiteral("severity"), severity},
                 {QStringLiteral("source"), QStringLiteral("vc3d")},
                 {QStringLiteral("text"), text},
                 {QStringLiteral("payload"), sanitized(payload)},
                 {QStringLiteral("serviceSequence"), QJsonValue::Null}});
}

QString SpiralController::beginConnection(
    const SpiralServiceProfile& profile, const QString& operationKind)
{
    const QJsonObject request{
        {QStringLiteral("profileId"), profile.id},
        {QStringLiteral("endpoint"), profile.baseUrl.toString()},
        {QStringLiteral("transport"),
         profile.transport == SpiralServiceProfile::Transport::SshTunnel
             ? QStringLiteral("ssh") : QStringLiteral("direct")},
    };
    if (profile.transport == SpiralServiceProfile::Transport::SshTunnel
        && (!SpiralSshTunnel::isSafeDestination(profile.sshDestination)
            || profile.remoteServicePort <= 0
            || profile.remoteServicePort > 65535)) {
        const QString operationId = startOperation(operationKind, true,
                                                   request);
        finishOperation(operationId, QStringLiteral("failed"), {},
                        tr("The configured SSH destination is invalid"));
        return operationId;
    }
    if (!profile.autoLaunch
        && profile.transport == SpiralServiceProfile::Transport::Direct
        && !SpiralServiceManager::isSafeDirectEndpoint(profile.baseUrl)) {
        const QString operationId = startOperation(operationKind, true, request);
        finishOperation(
            operationId, QStringLiteral("failed"), {},
            tr("The configured service endpoint must be credential-free HTTP(S)"));
        return operationId;
    }
    // GUI profile switches use this entry point directly. Supersede any older
    // attempt before the manager changes endpoint generations.
    cancelRunningConnectionAttempts(QStringLiteral("superseded"));
    const QString operationId = startOperation(operationKind, true,
                                               request);
    _manager->connectToService(profile);
    return operationId;
}

QString SpiralController::connectToService(const SpiralServiceProfile& profile)
{
    return beginConnection(profile, QStringLiteral("connect"));
}

QString SpiralController::disconnectFromService()
{
    // This is also the GUI disconnect/profile-switch path. Leaving an earlier
    // connection operation running would make later bridge connects conflict
    // forever even though its network generation has already been abandoned.
    cancelRunningConnectionAttempts(QStringLiteral("disconnected"));
    QStringList abandoned;
    for (auto it = _operations.cbegin(); it != _operations.cend(); ++it) {
        if (!isTerminal(it.value())
            && it.value().value(QStringLiteral("kind"))
                   != QLatin1String("disconnect")) {
            abandoned.append(it.key());
        }
    }
    const bool detachedRemoteWorkMayContinue = !_manager->ownsProcess();
    const QString operationId = startOperation(QStringLiteral("disconnect"), false);
    _manager->disconnectFromService();
    for (const QString& id : abandoned) {
        finishOperation(
            id, QStringLiteral("cancelled"),
            {{QStringLiteral("reason"), QStringLiteral("disconnected")},
             {QStringLiteral("detachedRemoteWorkMayContinue"),
              detachedRemoteWorkMayContinue}});
    }
    _runOperation.clear();
    _runAccepted = false;
    _runTargetIteration = -1;
    _stopOperation.clear();
    _uploadOperationByInput.clear();
    finishOperation(operationId, QStringLiteral("succeeded"));
    return operationId;
}

QString SpiralController::reconnect()
{
    cancelRunningConnectionAttempts(QStringLiteral("superseded"));
    const QString operationId = startOperation(QStringLiteral("reconnect"), true);
    _manager->reconnect();
    return operationId;
}

void SpiralController::ensureStarted()
{
    if (_manager->isReady() || hasRunningConnectionAttempt()) return;
    const QString operationId = startOperation(QStringLiteral("connect"), true);
    Q_UNUSED(operationId);
    _manager->ensureStarted();
}

void SpiralController::stopService()
{
    _manager->stopService();
}

QString SpiralController::rebuildSession(QJsonObject request)
{
    const QString id = startClientTransferOperation(
        QStringLiteral("rebuild"), false, request);
    if (id.isEmpty()) return {};
    _manager->rebuildSession(std::move(request));
    return id;
}

QString SpiralController::rebuildWithDefaults()
{
    const QString id = startClientTransferOperation(
        QStringLiteral("rebuild"), false,
        {{QStringLiteral("defaults"), true}});
    if (id.isEmpty()) return {};
    _manager->rebuildWithDefaults();
    return id;
}

QString SpiralController::rebuildOpaque(QJsonObject request)
{
    const QString id = startClientTransferOperation(
        QStringLiteral("rebuild"), false, request);
    if (id.isEmpty()) return {};
    _manager->rebuildOpaque(std::move(request));
    return id;
}

QString SpiralController::runIterations(int iterations,
                                        const QJsonObject& influenceConfig,
                                        const QJsonObject& runConfig,
                                        const QJsonObject& inputs)
{
    const QString id = startOperation(QStringLiteral("run"), true,
        {{QStringLiteral("iterations"), iterations},
         {QStringLiteral("influenceConfig"), influenceConfig},
         {QStringLiteral("runConfig"), runConfig},
         {QStringLiteral("inputs"), inputs}});
    _runOperation = id;
    _runObserved = false;
    _runAccepted = false;
    _runTargetIteration = -1;
    _manager->runIterations(iterations, influenceConfig, runConfig, inputs);
    return id;
}

QString SpiralController::stopAfterIteration()
{
    const QString id = startOperation(QStringLiteral("stop"), false);
    _stopOperation = id;
    _manager->stopAfterIteration();
    return id;
}

QString SpiralController::requestPreview()
{
    const QString id = startClientTransferOperation(
        QStringLiteral("preview_export"), false);
    if (id.isEmpty()) return {};
    _manager->requestPreview();
    return id;
}

QString SpiralController::saveCheckpoint(const QString& name)
{
    const QString id = startOperation(QStringLiteral("checkpoint_save"), false,
                                      {{QStringLiteral("name"), name}});
    _manager->saveCheckpoint(name);
    return id;
}

QString SpiralController::downloadCheckpoint(const QString& localPath)
{
    const QString id = startClientTransferOperation(
        QStringLiteral("checkpoint_download"), true,
        {{QStringLiteral("localPath"), localPath}});
    if (id.isEmpty()) return {};
    _manager->downloadCheckpoint(localPath);
    return id;
}

QString SpiralController::loadCheckpoint(const QString& hostPath,
                                         const QString& localPath,
                                         bool allowRebuild)
{
    const QString id = startClientTransferOperation(
        QStringLiteral("checkpoint_load"), false,
        {{QStringLiteral("hostPath"), hostPath},
         {QStringLiteral("localPath"), localPath},
         {QStringLiteral("allowRebuild"), allowRebuild}});
    if (id.isEmpty()) return {};
    _manager->loadCheckpoint(hostPath, localPath, allowRebuild);
    return id;
}

QString SpiralController::commitInputs()
{
    const QString id = startOperation(QStringLiteral("inputs_commit"), false);
    _manager->commitInputs();
    return id;
}

QString SpiralController::uploadPatch(const QString& directory,
                                      const QString& inputId)
{
    const QString id = startClientTransferOperation(
        QStringLiteral("input_upload"), true,
        {{QStringLiteral("kind"), QStringLiteral("patch")},
         {QStringLiteral("localPath"), directory},
         {QStringLiteral("inputId"), inputId}});
    if (id.isEmpty()) return {};
    _uploadOperationByInput.insert(inputId, id);
    _manager->uploadPatch(directory, inputId);
    return id;
}

QString SpiralController::uploadJsonInput(const QString& kind,
                                          const QString& filePath,
                                          const QString& inputId,
                                          const QString& role)
{
    const QString id = startClientTransferOperation(
        QStringLiteral("input_upload"), true,
        {{QStringLiteral("kind"), kind},
         {QStringLiteral("localPath"), filePath},
         {QStringLiteral("inputId"), inputId},
         {QStringLiteral("role"), role}});
    if (id.isEmpty()) return {};
    _uploadOperationByInput.insert(inputId, id);
    _manager->uploadJsonInput(kind, filePath, inputId, role);
    return id;
}

QString SpiralController::removeEphemeralInput(const QString& kind,
                                               const QString& inputId)
{
    const QString id = startOperation(QStringLiteral("input_remove"), false,
        {{QStringLiteral("kind"), kind}, {QStringLiteral("inputId"), inputId}});
    _manager->removeEphemeralInput(kind, inputId);
    return id;
}

void SpiralController::fetchPreviewFile(const QString& relativeName,
                                        FetchPreviewFileCallback done)
{
    _manager->fetchPreviewFile(relativeName, std::move(done));
}

void SpiralController::handleConnectionState(ConnectionState state,
                                             const QString& message)
{
    const bool attempting = state == ConnectionState::Starting
        || state == ConnectionState::Connecting
        || state == ConnectionState::Reconnecting;
    if (attempting && !_connectionAttemptActive)
        ++_connectionEpoch;
    _connectionAttemptActive = attempting;
    appendSyntheticEvent(QStringLiteral("connection"),
                         state == ConnectionState::Failed ? QStringLiteral("error")
                                                          : QStringLiteral("info"),
                         QStringLiteral("Spiral connection %1").arg(connectionStateName(state)),
                         {{QStringLiteral("state"), connectionStateName(state)},
                          {QStringLiteral("message"), message}});
    if (state == ConnectionState::Ready) {
        for (const QString& kind : {QStringLiteral("connect"), QStringLiteral("reconnect")}) {
            const QString id = firstRunning(kind);
            if (!id.isEmpty()) finishOperation(id, QStringLiteral("succeeded"));
        }
    } else if (state == ConnectionState::Failed) {
        for (const QString& kind : {QStringLiteral("connect"), QStringLiteral("reconnect")}) {
            const QString id = firstRunning(kind);
            if (!id.isEmpty()) finishOperation(id, QStringLiteral("failed"), {}, message);
        }
    }
    emit connectionStateChanged(state, message);
}

void SpiralController::handleSessionStatus(const QJsonObject& status)
{
    _sessionStatus = status;
    const QString state = status.value(QStringLiteral("state")).toString();
    reconcileRunStatus(status);
    if (!_stopOperation.isEmpty()
        && (state == QLatin1String("Idle") || state == QLatin1String("Error"))) {
        finishOperation(_stopOperation,
                        state == QLatin1String("Idle") ? QStringLiteral("succeeded")
                                                       : QStringLiteral("failed"),
                        status,
                        state == QLatin1String("Error")
                            ? status.value(QStringLiteral("error")).toString() : QString());
        _stopOperation.clear();
    }
    const QString previewOperation = firstRunning(QStringLiteral("preview_export"));
    if (!previewOperation.isEmpty()) {
        const QString publishError =
            status.value(QStringLiteral("preview_publish_error")).toString();
        if (!publishError.isEmpty()) {
            finishOperation(previewOperation, QStringLiteral("failed"), {}, publishError);
        } else {
            setOperationProgress(previewOperation,
                {{QStringLiteral("phase"),
                  status.value(QStringLiteral("preview_exporting")).toBool()
                      ? QStringLiteral("exporting")
                      : status.value(QStringLiteral("preview_artifact")).toObject().isEmpty()
                          ? QStringLiteral("accepted")
                          : QStringLiteral("downloading")},
                 {QStringLiteral("previewArtifact"),
                  status.value(QStringLiteral("preview_artifact"))}});
        }
    }
    emit sessionStatusChanged(status);
}

void SpiralController::reconcileRunStatus(const QJsonObject& status)
{
    if (_runOperation.isEmpty()) return;
    const QString state = status.value(QStringLiteral("state")).toString();
    const qint64 currentIteration =
        status.contains(QStringLiteral("current_iteration"))
            ? status.value(QStringLiteral("current_iteration")).toInteger(-1)
            : status.value(QStringLiteral("iteration")).toInteger(-1);
    const qint64 reportedTarget =
        status.value(QStringLiteral("target_iteration")).toInteger(-1);
    if (reportedTarget >= 0) _runTargetIteration = reportedTarget;
    if (state == QLatin1String("Running")) _runObserved = true;
    QJsonObject progress = _operations.value(_runOperation)
                               .value(QStringLiteral("progress")).toObject();
    progress[QStringLiteral("serviceState")] = state;
    progress[QStringLiteral("iteration")] = currentIteration;
    progress[QStringLiteral("targetIteration")] = _runTargetIteration;
    setOperationProgress(_runOperation, progress);

    if (state == QLatin1String("Error")) {
        finishOperation(_runOperation, QStringLiteral("failed"), {},
                        status.value(QStringLiteral("error")).toString());
        _runOperation.clear();
        _runAccepted = false;
        _runTargetIteration = -1;
        return;
    }

    // A one-iteration run can transition Running -> Idle entirely between two
    // 500 ms status polls. The accepted command response is itself an
    // authoritative status snapshot, and reaching its target while Idle is a
    // stronger completion proof than merely observing Running. Do not use an
    // arbitrary timeout: a genuinely active run remains running until either
    // Running is observed or the accepted target is reached.
    const bool acceptedTargetReached =
        _runAccepted && _runTargetIteration >= 0
        && currentIteration >= _runTargetIteration;
    if (state == QLatin1String("Idle")
        && (_runObserved || acceptedTargetReached)) {
        const bool cancelling = _operations.value(_runOperation)
                                    .value(QStringLiteral("cancellationRequested")).toBool();
        finishOperation(_runOperation,
                        cancelling ? QStringLiteral("cancelled")
                                   : QStringLiteral("succeeded"), status);
        _runOperation.clear();
        _runAccepted = false;
        _runTargetIteration = -1;
    }
}

void SpiralController::resolveManagerCommand(const QString& kind,
                                             const QJsonObject& result,
                                             const QString& error)
{
    const QString id = firstRunning(kind);
    if (id.isEmpty()) {
        // Cancelling a run sends the service's stop command without creating
        // a second public operation. A failed stop must not leave the run in
        // a permanently "cancellation requested" state.
        if (kind == QLatin1String("stop") && !_runOperation.isEmpty()
            && !error.isEmpty()
            && _operations.value(_runOperation)
                   .value(QStringLiteral("cancellationRequested"))
                   .toBool()) {
            finishOperation(_runOperation, QStringLiteral("failed"), {}, error);
            _runOperation.clear();
            _runAccepted = false;
            _runTargetIteration = -1;
        }
        return;
    }
    if (!error.isEmpty()) {
        finishOperation(id, QStringLiteral("failed"), {}, error);
        if (id == _runOperation) {
            _runOperation.clear();
            _runAccepted = false;
            _runTargetIteration = -1;
        }
        if (id == _stopOperation) _stopOperation.clear();
        return;
    }
    if (kind == QLatin1String("run") || kind == QLatin1String("stop")
        || kind == QLatin1String("preview_export")) {
        setOperationProgress(id, {{QStringLiteral("phase"), QStringLiteral("accepted")},
                                  {QStringLiteral("response"), sanitized(result)}});
        if (kind == QLatin1String("run")) {
            _runAccepted = result.value(QStringLiteral("accepted")).toBool(false);
            reconcileRunStatus(result);
        }
        return;
    }
    finishOperation(id, QStringLiteral("succeeded"), result);
}

QJsonObject SpiralController::status() const
{
    const SpiralServiceProfile current = _manager->profile();
    QJsonObject endpoint{
        {QStringLiteral("profileId"), current.id},
        {QStringLiteral("name"), current.name},
        {QStringLiteral("transport"),
         current.transport == SpiralServiceProfile::Transport::SshTunnel
             ? QStringLiteral("ssh") : QStringLiteral("direct")},
        {QStringLiteral("ownedLocalService"), _manager->ownsProcess()},
    };
    if (current.transport == SpiralServiceProfile::Transport::Direct)
        endpoint[QStringLiteral("baseUrl")] = sanitized(current.baseUrl.toString(),
                                                         QStringLiteral("endpointUrl"));
    else
        endpoint[QStringLiteral("sshDestination")] = current.sshDestination;
    QJsonArray activeOperations;
    for (const QJsonValue& value : operations())
        if (value.toObject().value(QStringLiteral("state")).toString()
            == QLatin1String("running"))
            activeOperations.append(value);
    return {{QStringLiteral("available"), true},
            {QStringLiteral("apiVersion"), SpiralServiceManager::kApiVersion},
            {QStringLiteral("connectionState"), connectionStateName(connectionState())},
            {QStringLiteral("connectionEpoch"), qint64(_connectionEpoch)},
            {QStringLiteral("ready"), isReady()},
            {QStringLiteral("hasActiveSession"), hasActiveSession()},
            {QStringLiteral("endpoint"), endpoint},
            {QStringLiteral("latestEventCursor"), _nextEventCursor},
            {QStringLiteral("eventCount"), qint64(_events.size())},
            {QStringLiteral("eventBytes"), qint64(_eventBytes)},
            {QStringLiteral("serviceSequence"), _lastServiceSequence},
            {QStringLiteral("serviceCursorReset"), _lastServiceCursorReset},
            {QStringLiteral("serviceDropped"), _lastServiceDropped},
            {QStringLiteral("activeOperations"), activeOperations},
            {QStringLiteral("session"), sanitized(_sessionStatus)}};
}

QJsonObject SpiralController::profiles() const
{
    QSettings settings(vc3d::settingsFilePath(), QSettings::IniFormat);
    QStringList ids = settings.value(QStringLiteral("spiral/profile_ids")).toStringList();
    if (!ids.contains(QStringLiteral("localhost"))) ids.prepend(QStringLiteral("localhost"));
    QJsonArray values;
    for (const QString& id : ids) {
        SpiralServiceProfile profile = id == QLatin1String("localhost")
            ? SpiralServiceProfile::localhostProfile(&settings)
            : SpiralServiceProfile::load(settings, id);
        QJsonObject item{
            {QStringLiteral("profileId"), profile.id},
            {QStringLiteral("name"), profile.name},
            {QStringLiteral("mode"), profile.autoLaunch ? QStringLiteral("local")
                : profile.transport == SpiralServiceProfile::Transport::SshTunnel
                    ? QStringLiteral("ssh") : QStringLiteral("direct")},
            {QStringLiteral("credentialSource"), profile.autoLaunch
                ? QStringLiteral("generated")
                : profile.transport == SpiralServiceProfile::Transport::SshTunnel
                    ? QStringLiteral("ssh_auto") : QStringLiteral("environment")},
        };
        if (!profile.autoLaunch
            && profile.transport == SpiralServiceProfile::Transport::Direct)
            item[QStringLiteral("endpoint")] = sanitized(
                profile.baseUrl.toString(), QStringLiteral("endpointUrl"));
        if (profile.transport == SpiralServiceProfile::Transport::SshTunnel) {
            item[QStringLiteral("sshDestination")] = profile.sshDestination;
            item[QStringLiteral("remoteServicePort")] = profile.remoteServicePort;
        }
        item[QStringLiteral("credentialAvailable")] = profile.autoLaunch
            || profile.transport == SpiralServiceProfile::Transport::SshTunnel
            || !qEnvironmentVariableIsEmpty("SPIRAL_API_KEY");
        values.append(item);
    }
    return {{QStringLiteral("profiles"), values},
            {QStringLiteral("selectedProfileId"),
             settings.value(QStringLiteral("spiral/selected_profile"),
                            QStringLiteral("localhost")).toString()}};
}

QJsonObject SpiralController::configuration() const
{
    return {{QStringLiteral("available"), !_configuration.isEmpty()},
            {QStringLiteral("configuration"), sanitized(_configuration)}};
}

QJsonObject SpiralController::dataset() const
{
    return {{QStringLiteral("available"), !_dataset.isEmpty()},
            {QStringLiteral("dataset"), sanitized(_dataset)}};
}

QJsonObject SpiralController::events(qint64 cursor, int limit) const
{
    limit = std::clamp(limit, 1, 200);
    const qint64 earliest = _events.empty() ? _nextEventCursor + 1
                                            : _events.front().cursor;
    bool reset = false;
    qint64 dropped = 0;
    qint64 effective = cursor;
    if (cursor > _nextEventCursor) {
        reset = true;
        effective = _nextEventCursor;
    } else if (_events.empty() && cursor < _nextEventCursor) {
        reset = true;
        dropped = _nextEventCursor - cursor;
        effective = _nextEventCursor;
    } else if (!_events.empty() && cursor < earliest - 1) {
        reset = true;
        dropped = earliest - cursor - 1;
        effective = earliest - 1;
    }
    QJsonArray values;
    qint64 next = effective;
    for (const EventRecord& record : _events) {
        if (record.cursor <= effective) continue;
        if (values.size() >= limit) break;
        values.append(record.value);
        next = record.cursor;
    }
    return {{QStringLiteral("events"), values},
            {QStringLiteral("nextCursor"), next},
            {QStringLiteral("latestCursor"), _nextEventCursor},
            {QStringLiteral("dropped"), dropped},
            {QStringLiteral("cursorReset"), reset},
            {QStringLiteral("connectionEpoch"), qint64(_connectionEpoch)}};
}

QJsonObject SpiralController::operation(const QString& operationId) const
{
    return _operations.value(operationId);
}

QJsonArray SpiralController::operations() const
{
    QJsonArray values;
    for (auto it = _operationOrder.crbegin(); it != _operationOrder.crend(); ++it) {
        const auto found = _operations.constFind(*it);
        if (found != _operations.constEnd()) values.append(found.value());
    }
    return values;
}

bool SpiralController::resolveCredential(const QString& source,
                                         const QString& reference,
                                         QString* credential,
                                         QString* error) const
{
    if (source == QLatin1String("ssh_auto")) {
        credential->clear();
        return true;
    }
    if (source == QLatin1String("environment")) {
        static const QRegularExpression name(
            QStringLiteral("^[A-Za-z_][A-Za-z0-9_]*$"));
        if (!name.match(reference).hasMatch()) {
            *error = tr("credentialRef must be an environment-variable name");
            return false;
        }
        *credential = qEnvironmentVariable(reference.toUtf8().constData());
        if (credential->isEmpty()) {
            *error = tr("The configured credential environment variable is missing or empty");
            return false;
        }
        return true;
    }
    if (source == QLatin1String("file")) {
        QFile file(reference);
        if (!QFileInfo(file).isFile() || !file.open(QIODevice::ReadOnly)) {
            *error = tr("The configured credential file is missing or unreadable");
            return false;
        }
        *credential = QString::fromUtf8(file.readLine()).trimmed();
        if (credential->isEmpty()) {
            *error = tr("The configured credential file is empty");
            return false;
        }
        return true;
    }
    *error = tr("Unsupported credential source");
    return false;
}

bool SpiralController::profileFromRequest(const QJsonObject& request,
                                          SpiralServiceProfile* profile,
                                          QJsonObject* reconnectSpec,
                                          QString* error,
                                          int* errorCode) const
{
    *errorCode = -32602;
    const QString profileId = request.value(QStringLiteral("profileId")).toString();
    const QString mode = request.value(QStringLiteral("mode")).toString();
    if (profileId.isEmpty() == mode.isEmpty()) {
        *error = tr("Specify exactly one of profileId or mode");
        return false;
    }
    QJsonObject spec;
    if (!profileId.isEmpty()) {
        for (const QString& field : {
                 QStringLiteral("endpoint"), QStringLiteral("sshDestination"),
                 QStringLiteral("remoteServicePort"), QStringLiteral("datasetRoot"),
                 QStringLiteral("outputRoot"), QStringLiteral("cacheRoot"),
                 QStringLiteral("localRootPrefix")}) {
            if (request.contains(field)) {
                *error = tr("%1 is valid only for an ephemeral mode connection")
                             .arg(field);
                return false;
            }
        }
        QSettings settings(vc3d::settingsFilePath(), QSettings::IniFormat);
        const QStringList ids = settings.value(QStringLiteral("spiral/profile_ids")).toStringList();
        if (profileId == QLatin1String("localhost"))
            *profile = SpiralServiceProfile::localhostProfile(&settings);
        else if (ids.contains(profileId))
            *profile = SpiralServiceProfile::load(settings, profileId);
        else {
            *errorCode = -32007;
            *error = tr("Unknown Spiral profile");
            return false;
        }
        spec = {{QStringLiteral("profileId"), profileId}};
    } else {
        profile->id = QStringLiteral("ephemeral-%1").arg(mode);
        profile->name = tr("Ephemeral %1 connection").arg(mode);
        if (mode == QLatin1String("local")) {
            for (const QString& field : {
                     QStringLiteral("endpoint"), QStringLiteral("sshDestination"),
                     QStringLiteral("remoteServicePort"),
                     QStringLiteral("localRootPrefix")}) {
                if (request.contains(field)) {
                    *error = tr("%1 is not valid in local mode").arg(field);
                    return false;
                }
            }
            profile->autoLaunch = true;
            profile->datasetRoot = request.value(QStringLiteral("datasetRoot")).toString().trimmed();
            profile->outputRoot = request.value(QStringLiteral("outputRoot")).toString().trimmed();
            profile->cacheRoot = request.value(QStringLiteral("cacheRoot")).toString().trimmed();
            if (profile->datasetRoot.isEmpty()) {
                *error = tr("Local mode requires datasetRoot");
                return false;
            }
            if (!QFileInfo(profile->datasetRoot).isAbsolute()
                || !QFileInfo(profile->datasetRoot).isDir()) {
                *errorCode = -32007;
                *error = tr("datasetRoot must be an existing absolute directory");
                return false;
            }
            for (const auto& path : {profile->outputRoot, profile->cacheRoot}) {
                if (!path.isEmpty() && !QFileInfo(path).isAbsolute()) {
                    *error = tr("outputRoot and cacheRoot must be absolute when supplied");
                    return false;
                }
            }
        } else if (mode == QLatin1String("direct")) {
            for (const QString& field : {
                     QStringLiteral("sshDestination"),
                     QStringLiteral("remoteServicePort"),
                     QStringLiteral("datasetRoot"), QStringLiteral("outputRoot"),
                     QStringLiteral("cacheRoot"), QStringLiteral("localRootPrefix")}) {
                if (request.contains(field)) {
                    *error = tr("%1 is not valid in direct mode").arg(field);
                    return false;
                }
            }
            profile->baseUrl = QUrl(request.value(QStringLiteral("endpoint")).toString());
            if (!SpiralServiceManager::isSafeDirectEndpoint(profile->baseUrl)) {
                *error = tr("endpoint must be an HTTP(S) base URL without userinfo, query, or fragment");
                return false;
            }
        } else if (mode == QLatin1String("ssh")) {
            for (const QString& field : {
                     QStringLiteral("endpoint"), QStringLiteral("datasetRoot"),
                     QStringLiteral("outputRoot"), QStringLiteral("cacheRoot")}) {
                if (request.contains(field)) {
                    *error = tr("%1 is not valid in SSH mode").arg(field);
                    return false;
                }
            }
            profile->transport = SpiralServiceProfile::Transport::SshTunnel;
            profile->sshDestination = request.value(QStringLiteral("sshDestination")).toString();
            profile->remoteServicePort = request.value(QStringLiteral("remoteServicePort")).toInt();
            profile->localRootPrefix = request.value(QStringLiteral("localRootPrefix")).toString().trimmed();
            if (!SpiralSshTunnel::isSafeDestination(profile->sshDestination)
                || profile->remoteServicePort <= 0
                || profile->remoteServicePort > 65535) {
                *error = tr("SSH mode requires a safe [user@]host destination and remoteServicePort 1-65535");
                return false;
            }
        } else {
            *error = tr("mode must be local, direct, or ssh");
            return false;
        }
        spec = request;
    }

    if (!profile->autoLaunch
        && profile->transport == SpiralServiceProfile::Transport::Direct
        && !SpiralServiceManager::isSafeDirectEndpoint(profile->baseUrl)) {
        *error = tr("The selected profile has an unsafe or invalid HTTP(S) endpoint");
        return false;
    }
    if (!profile->autoLaunch
        && profile->transport == SpiralServiceProfile::Transport::SshTunnel
        && (!SpiralSshTunnel::isSafeDestination(profile->sshDestination)
            || profile->remoteServicePort <= 0
            || profile->remoteServicePort > 65535)) {
        *error = tr("The selected profile has an invalid SSH destination or service port");
        return false;
    }

    QString source = request.value(QStringLiteral("credentialSource")).toString();
    QString reference = request.value(QStringLiteral("credentialRef")).toString();
    if (request.contains(QStringLiteral("credentialRef"))
        && source != QLatin1String("environment")
        && source != QLatin1String("file")) {
        *error = tr("credentialRef is valid only with environment or file credentials");
        return false;
    }
    if (source.isEmpty() || source == QLatin1String("default")) {
        if (profile->autoLaunch) source = QStringLiteral("generated");
        else if (profile->transport == SpiralServiceProfile::Transport::SshTunnel)
            source = QStringLiteral("ssh_auto");
        else {
            source = QStringLiteral("environment");
            reference = QStringLiteral("SPIRAL_API_KEY");
        }
    }
    if (profile->autoLaunch) {
        if (source != QLatin1String("generated") && source != QLatin1String("default")) {
            *error = tr("Local mode generates its credential internally");
            return false;
        }
    } else {
        if ((source == QLatin1String("environment") || source == QLatin1String("file"))
            && reference.isEmpty()) {
            *error = tr("credentialRef is required for environment or file credentials");
            return false;
        }
        if (source == QLatin1String("ssh_auto")
            && profile->transport != SpiralServiceProfile::Transport::SshTunnel) {
            *error = tr("ssh_auto credentials are valid only in SSH mode");
            return false;
        }
        if (!resolveCredential(source, reference, &profile->apiKey, error)) return false;
    }
    spec[QStringLiteral("credentialSource")] = source;
    if (!reference.isEmpty())
        spec[QStringLiteral("credentialRef")] = reference;
    // Never surface this reconnect specification in status, events, profiles,
    // or operation records. It remains private and is not persisted.
    *reconnectSpec = spec;
    return true;
}

QString SpiralController::connectFromRequest(const QJsonObject& request,
                                             QString* error, int* errorCode)
{
    if (hasRunningConnectionAttempt()) {
        *errorCode = -32004;
        *error = tr("A Spiral connection operation is already running");
        return {};
    }
    SpiralServiceProfile profile;
    QJsonObject spec;
    if (!profileFromRequest(request, &profile, &spec, error, errorCode)) return {};
    _lastConnectionSpec = spec;
    return connectToService(profile);
}

QString SpiralController::reconnectFromRequest(QString* error, int* errorCode)
{
    if (hasRunningConnectionAttempt()) {
        *errorCode = -32004;
        *error = tr("A Spiral connection operation is already running");
        return {};
    }
    if (!_lastConnectionSpec.isEmpty()) {
        SpiralServiceProfile profile;
        QJsonObject spec;
        if (!profileFromRequest(
                _lastConnectionSpec, &profile, &spec, error, errorCode)) {
            return {};
        }
        _lastConnectionSpec = spec;
        return beginConnection(profile, QStringLiteral("reconnect"));
    }
    if (_manager->profile().id.isEmpty()) {
        *errorCode = -32004;
        *error = tr("No previous Spiral connection is available");
        return {};
    }
    return reconnect();
}

QString SpiralController::disconnectFromRequest(bool force, QString* error,
                                                int* errorCode)
{
    bool hasActiveOperations = false;
    for (auto it = _operations.cbegin(); it != _operations.cend(); ++it)
        if (!isTerminal(it.value())
            && it.value().value(QStringLiteral("kind")) != QLatin1String("disconnect"))
            hasActiveOperations = true;
    if (!force && (_manager->ownsProcess() || hasActiveOperations)) {
        *errorCode = -32010;
        *error = tr("Disconnecting an owned service or abandoning active operations requires force=true; remote work may continue");
        return {};
    }
    if (force) {
        QStringList active;
        for (auto it = _operations.cbegin(); it != _operations.cend(); ++it)
            if (!isTerminal(it.value())
                && it.value().value(QStringLiteral("kind")) != QLatin1String("disconnect"))
                active.append(it.key());
        // Stop all client work first. This aborts HTTP transfers and artifact
        // downloads without issuing a stop command to a remote service. User
        // destinations remain atomic; remove only their unpublished partials.
        _manager->cancelClientTransfers();
        for (const QString& id : active) {
            const QJsonObject operation = _operations.value(id);
            if (operation.value(QStringLiteral("kind"))
                == QLatin1String("checkpoint_download")) {
                const QString path = operation.value(QStringLiteral("request")).toObject()
                                         .value(QStringLiteral("localPath")).toString();
                if (!path.isEmpty()) QFile::remove(path + QStringLiteral(".part"));
            }
        }

        const QString disconnectId =
            startOperation(QStringLiteral("disconnect"), false);
        _manager->disconnectFromService();
        for (const QString& id : active) {
            const QString kind = _operations.value(id).value(QStringLiteral("kind")).toString();
            finishOperation(id, QStringLiteral("cancelled"),
                {{QStringLiteral("detachedRemoteWorkMayContinue"),
                  kind != QLatin1String("connect") && kind != QLatin1String("reconnect")}});
        }
        _runOperation.clear();
        _runAccepted = false;
        _runTargetIteration = -1;
        _stopOperation.clear();
        _uploadOperationByInput.clear();
        finishOperation(disconnectId, QStringLiteral("succeeded"));
        return disconnectId;
    }
    return disconnectFromService();
}

bool SpiralController::cancelOperation(const QString& operationId,
                                       QString* error, int* errorCode)
{
    auto it = _operations.find(operationId);
    if (it == _operations.end()) {
        *errorCode = -32007;
        *error = tr("Unknown Spiral operation");
        return false;
    }
    if (isTerminal(it.value())) return true;
    QJsonObject operation = it.value();
    if (!operation.value(QStringLiteral("cancellable")).toBool()) {
        *errorCode = -32010;
        *error = tr("Cancellation cannot be guaranteed for this accepted operation");
        return false;
    }
    operation[QStringLiteral("cancellationRequested")] = true;
    operation[QStringLiteral("cancellationRequestedAt")] = now();
    it.value() = operation;
    emit operationChanged(operation);
    const QString kind = operation.value(QStringLiteral("kind")).toString();
    if (kind == QLatin1String("run")) {
        _manager->stopAfterIteration();
        return true;
    }
    if (kind == QLatin1String("connect") || kind == QLatin1String("reconnect")) {
        _manager->disconnectFromService();
        finishOperation(operationId, QStringLiteral("cancelled"));
        return true;
    }
    if (kind == QLatin1String("checkpoint_download")) {
        const QString path = operation.value(QStringLiteral("request")).toObject()
                                 .value(QStringLiteral("localPath")).toString();
        _manager->cancelCheckpointDownload();
        QFile::remove(path + QStringLiteral(".part"));
        finishOperation(operationId, QStringLiteral("cancelled"));
        return true;
    }
    if (kind == QLatin1String("input_upload")) {
        const QString inputId = operation.value(QStringLiteral("request"))
                                    .toObject()
                                    .value(QStringLiteral("inputId"))
                                    .toString();
        if (!inputId.isEmpty()) _uploadOperationByInput.remove(inputId);
        _manager->cancelInputUpload();
        finishOperation(operationId, QStringLiteral("cancelled"));
        return true;
    }
    *errorCode = -32010;
    *error = tr("Cancellation is not supported for this operation");
    return false;
}

void SpiralController::replayCachedState()
{
    emit connectionStateChanged(connectionState(), {});
    if (!_configuration.isEmpty()) emit configurationCatalogChanged(_configuration);
    if (!_dataset.isEmpty()) emit datasetResolved(_dataset);
    if (!_sessionStatus.isEmpty()) emit sessionStatusChanged(_sessionStatus);
    emit sessionActiveChanged(hasActiveSession());
    if (!_lastPreviewPath.isEmpty())
        emit previewAvailable(_lastPreviewPath, _lastPreviewGeneration);
}
