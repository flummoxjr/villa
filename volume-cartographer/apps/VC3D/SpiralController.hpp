#pragma once

#include "SpiralServiceManager.hpp"
#include "SpiralServiceProfile.hpp"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QStringList>

#include <deque>
#include <functional>

class SpiralControllerTest;

// Application-lifetime authority for Spiral. CWindow owns exactly one
// instance; workspaces and the Agent Bridge are consumers of this controller,
// never owners of an HTTP poller.
class SpiralController final : public QObject
{
    Q_OBJECT
public:
    using FetchPreviewFileCallback = SpiralServiceManager::FetchPreviewFileCallback;
    using ConnectionState = SpiralServiceManager::ConnectionState;

    explicit SpiralController(QObject* parent = nullptr);
    ~SpiralController() override = default;

    ConnectionState connectionState() const { return _manager->connectionState(); }
    bool isReady() const { return _manager->isReady(); }
    bool hasActiveSession() const { return _manager->hasActiveSession(); }
    bool ownsProcess() const { return _manager->ownsProcess(); }
    QJsonObject advertisedDataset() const { return _dataset; }
    const SpiralServiceProfile& profile() const { return _manager->profile(); }
    QStringList serviceCheckpoints() const { return _manager->serviceCheckpoints(); }

    // GUI-compatible façade. Returning an operation id is additive: existing
    // call sites intentionally ignore it, while bridge callers retain it.
    QString connectToService(const SpiralServiceProfile& profile);
    QString disconnectFromService();
    QString reconnect();
    void ensureStarted();
    void stopService();
    QString rebuildSession(QJsonObject request);
    QString rebuildWithDefaults();
    QString rebuildOpaque(QJsonObject request);
    QString runIterations(int iterations, const QJsonObject& influenceConfig,
                          const QJsonObject& runConfig,
                          const QJsonObject& inputs = {});
    QString stopAfterIteration();
    QString requestPreview();
    QString saveCheckpoint(const QString& name);
    QString downloadCheckpoint(const QString& localPath);
    QString loadCheckpoint(const QString& hostPath, const QString& localPath,
                           bool allowRebuild = false);
    QString commitInputs();
    QString uploadPatch(const QString& directory, const QString& inputId);
    QString uploadJsonInput(const QString& kind, const QString& filePath,
                            const QString& inputId, const QString& role = {});
    QString removeEphemeralInput(const QString& kind, const QString& inputId);
    void fetchPreviewFile(const QString& relativeName, FetchPreviewFileCallback done);

    // Credential-safe Agent Bridge entry points.
    QString connectFromRequest(const QJsonObject& request, QString* error,
                               int* errorCode);
    QString reconnectFromRequest(QString* error, int* errorCode);
    QString disconnectFromRequest(bool force, QString* error, int* errorCode);

    QJsonObject status() const;
    QJsonObject profiles() const;
    QJsonObject configuration() const;
    QJsonObject dataset() const;
    QJsonObject events(qint64 cursor, int limit) const;
    QJsonObject operation(const QString& operationId) const;
    QJsonArray operations() const;
    // Artifact downloads and local uploads share bounded client transport
    // resources. Bridge callers use this to reject conflicting launches
    // before creating an operation record.
    bool hasActiveClientTransferOperation() const;
    bool cancelOperation(const QString& operationId, QString* error,
                         int* errorCode);
    qint64 latestEventCursor() const { return _nextEventCursor; }

    // Replays controller state to a newly reconstructed workspace. Emission is
    // queued by the workspace after all of its consumers have connected.
    void replayCachedState();

signals:
    // GUI-facing signal surface mirrors SpiralServiceManager.
    void connectionStateChanged(SpiralServiceManager::ConnectionState state,
                                const QString& message);
    void serviceStateChanged(const QString& state);
    void datasetResolved(const QJsonObject& resolution);
    void configurationCatalogChanged(const QJsonObject& catalog);
    void configurationReviewRequested();
    void sessionSynchronized(const QJsonObject& sessionRequest,
                             const QJsonObject& status);
    void sessionStatusChanged(const QJsonObject& status);
    void sessionActiveChanged(bool active);
    void previewAvailable(const QString& manifestPath, qint64 generation);
    void previewTransferProgress(const QString& phase, const QString& fileName,
                                 int filesComplete, int totalFiles,
                                 qint64 bytesReceived, qint64 totalBytes);
    void checkpointDownloadProgress(const QString& phase,
                                    qint64 bytesReceived, qint64 totalBytes);
    void checkpointDownloadFinished(const QString& localPath, const QString& error);
    void checkpointUploadProgress(qint64 sentBytes, qint64 totalBytes);
    void checkpointLoaded(const QString& hostPath, qint64 restoredIteration);
    void checkpointLoadRefused(const QString& hostPath, const QString& localPath,
                               const QStringList& reasons, const QString& stage,
                               const QString& message);
    void inputUploadFinished(const QString& inputId, const QString& error);
    void commitInputsFinished(const QStringList& committedIds, const QString& error);
    void logMessage(const QString& message);
    void errorOccurred(const QString& message);

    // Bridge notification source. The payload is the same record returned by
    // events(), so notification and polling can be deduplicated by cursor.
    void structuredEvent(const QJsonObject& event);
    void operationChanged(const QJsonObject& operation);

private:
    struct EventRecord {
        qint64 cursor = 0;
        qsizetype bytes = 0;
        QJsonObject value;
    };

    QString startOperation(const QString& kind, bool cancellable,
                           const QJsonObject& request = {});
    QString startClientTransferOperation(const QString& kind, bool cancellable,
                                         const QJsonObject& request = {});
    void finishOperation(const QString& operationId, const QString& state,
                         const QJsonObject& result = {},
                         const QString& error = {});
    void setOperationProgress(const QString& operationId,
                              const QJsonObject& progress);
    QString firstRunning(const QString& kind) const;
    bool hasRunningConnectionAttempt() const;
    void cancelRunningConnectionAttempts(const QString& reason);
    QString takeRunning(const QString& kind);
    void pruneOperations();
    void appendEvent(QJsonObject event);
    void appendSyntheticEvent(const QString& kind, const QString& severity,
                              const QString& text, const QJsonObject& payload = {});
    void resolveManagerCommand(const QString& kind, const QJsonObject& result,
                               const QString& error);
    void reconcileRunStatus(const QJsonObject& status);
    void handleSessionStatus(const QJsonObject& status);
    void handleConnectionState(ConnectionState state, const QString& message);
    bool resolveCredential(const QString& source, const QString& reference,
                           QString* credential, QString* error) const;
    bool profileFromRequest(const QJsonObject& request,
                            SpiralServiceProfile* profile,
                            QJsonObject* reconnectSpec,
                            QString* error, int* errorCode) const;
    QString beginConnection(const SpiralServiceProfile& profile,
                            const QString& operationKind);
    static QJsonValue sanitized(const QJsonValue& value, const QString& key = {});
    static QString connectionStateName(ConnectionState state);
    static QString now();

    SpiralServiceManager* _manager = nullptr;
    QJsonObject _configuration;
    QJsonObject _dataset;
    QJsonObject _sessionStatus;
    QString _lastPreviewPath;
    qint64 _lastPreviewGeneration = -1;
    quint64 _connectionEpoch = 0;
    qint64 _lastServiceSequence = 0;
    bool _lastServiceCursorReset = false;
    qint64 _lastServiceDropped = 0;
    bool _connectionAttemptActive = false;

    qint64 _nextEventCursor = 0;
    qsizetype _eventBytes = 0;
    std::deque<EventRecord> _events;

    QHash<QString, QJsonObject> _operations;
    QStringList _operationOrder;
    QHash<QString, QStringList> _runningByKind;
    QHash<QString, QString> _uploadOperationByInput;
    QString _runOperation;
    QString _stopOperation;
    bool _runObserved = false;
    bool _runAccepted = false;
    qint64 _runTargetIteration = -1;
    QJsonObject _lastConnectionSpec;

    friend class SpiralControllerTest;
};
